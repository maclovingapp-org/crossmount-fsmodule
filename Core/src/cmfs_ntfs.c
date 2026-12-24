/*
 * cmfs_ntfs.c - the NTFS backend of the Crossmount file system core, on top of the vendored
 * libntfs-3g 2026.12.17.
 *
 * Copyright (c) 2026 Macloving. GPL-2.0-or-later, see FSModule/LICENSE.
 *
 * Safety rules (this code writes to people's disks):
 *   - Nothing here repairs a volume. Mounts never use NTFS_MNT_RECOVER or
 *     NTFS_MNT_IGNORE_HIBERFILE, never reset $LogFile, never remove hiberfil.sys and never
 *     clear a dirty flag that was set when we found the volume.
 *   - A read-write mount sets the NTFS dirty flag before the first change reaches the disk
 *     and clears it on a clean unmount, after everything else is on the device. A volume
 *     unplugged while mounted therefore stays marked dirty: Windows checks it on next use and
 *     this backend refuses to write to it until then. (ntfs-3g itself never sets the flag;
 *     cmfs.h asks for "marks the volume clean" on unmount, which needs it.) If a device
 *     write failed during the mount the flag is left set on purpose.
 *   - libntfs-3g must never have two in-memory copies of one inode ("NEVER REOPEN an inode",
 *     inode.c). The open-file cache below only ever holds plain data files (no directory,
 *     no reparse point, no system file), and every operation that could make the library
 *     open such a file by number (unlink, rename, link, xattr changes, resolving a Windows
 *     symlink) first writes back and closes the cached copy.
 *   - The library never prints anything: its log handler is the null handler and every
 *     level is off. Nothing here logs names, paths or contents.
 *
 * Inode numbers are MFT record numbers (root = 5). Records 0-15 (the metafiles and $Extend)
 * are not reachable through this backend at all.
 */
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/disk.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cmfs_internal.h"

#include <ntfs-3g/types.h>
#include <ntfs-3g/layout.h>
#include <ntfs-3g/attrib.h>
#include <ntfs-3g/bootsect.h>
#include <ntfs-3g/device.h>
#include <ntfs-3g/dir.h>
#include <ntfs-3g/index.h>
#include <ntfs-3g/inode.h>
#include <ntfs-3g/logfile.h>
#include <ntfs-3g/logging.h>
#include <ntfs-3g/mft.h>
#include <ntfs-3g/mst.h>
#include <ntfs-3g/ntfstime.h>
#include <ntfs-3g/reparse.h>
#include <ntfs-3g/cache.h>
#include <ntfs-3g/unistr.h>
#include <ntfs-3g/volume.h>

/* Name helpers from cmfs_names.c (the NTFS backend is their only user). */
#define NM_SFM      0x1
#define NM_TRAILING 0x2
#define NM_RESERVED 0x4
#define NM_NOLIMIT  0x8
int cmfs_ntfs_name_encode(const char *utf8, size_t len, int flags, uint16_t **out_utf16, int *out_len);
int cmfs_ntfs_name_decode(const uint16_t *utf16, int len, int flags, char *out, size_t outsize, size_t *outlen);

#define NAME_BUF 1024              /* 255 UTF-16 units -> at most 765 UTF-8 bytes */
#define COOKIE_END 0x7fffffffffffffffULL
#define OF_MAX 64                  /* open data files kept between calls */
#define OF_SYNC_BYTES (64ull << 20) /* write an open file's MFT record back at least this often */
#define NTFS_UID 99
#define NTFS_GID 99

/* ---------------------------------------------------------------------------------------
 * Small helpers
 * ------------------------------------------------------------------------------------- */

static int neg_errno(int fallback) {
    int e = errno;
    return -(e > 0 ? e : fallback);
}

static void quiet_library(void) {
    ntfs_log_set_handler(ntfs_log_handler_null);
    ntfs_log_clear_levels(UINT32_MAX);
}

/* NTFS time (100 ns since 1601, UTC) <-> timespec, with floor division for dates before 1970. */
static struct timespec nt2ts(ntfs_time t) {
    s64 v;
    /* A damaged record can hold any 64-bit value. */
    if (__builtin_sub_overflow(sle64_to_cpu(t), (s64)NTFS_TIME_OFFSET, &v)) v = INT64_MIN;
    s64 sec = v / 10000000, rem = v % 10000000;
    if (rem < 0) { rem += 10000000; sec--; }
    struct timespec ts = { .tv_sec = (time_t)sec, .tv_nsec = (long)(rem * 100) };
    return ts;
}

static ntfs_time ts2nt(struct timespec ts) {
    s64 v;
    if (__builtin_mul_overflow((s64)ts.tv_sec, (s64)10000000, &v)
        || __builtin_add_overflow(v, (s64)(ts.tv_nsec / 100) + (s64)NTFS_TIME_OFFSET, &v))
        v = ts.tv_sec < 0 ? 0 : INT64_MAX;
    return cpu_to_sle64(v);
}

static int ino_reachable(cmfs_ino ino) {
    return ino == FILE_root || (ino >= FILE_first_user && ino <= MFT_REF_MASK_CPU);
}

/* ---------------------------------------------------------------------------------------
 * Device operations over cmfs_device
 * ------------------------------------------------------------------------------------- */

typedef struct devctx {
    const cmfs_device *dev;
    s64 pos;
    int io_error; /* a device write failed during this mount */
} devctx;

static devctx *DC(struct ntfs_device *nd) { return (devctx *)nd->d_private; }

static int dev_open(struct ntfs_device *nd, int flags) {
    if (NDevOpen(nd)) { errno = EBUSY; return -1; }
    devctx *dc = DC(nd);
    if ((flags & O_ACCMODE) != O_RDONLY && !dc->dev->writable) { errno = EROFS; return -1; }
    if ((flags & O_ACCMODE) == O_RDONLY) NDevSetReadOnly(nd);
    else NDevClearReadOnly(nd);
    NDevSetBlock(nd);
    NDevSetOpen(nd);
    dc->pos = 0;
    return 0;
}

static int dev_close(struct ntfs_device *nd) {
    if (!NDevOpen(nd)) { errno = EBADF; return -1; }
    NDevClearOpen(nd);
    return 0;
}

static s64 dev_seek(struct ntfs_device *nd, s64 offset, int whence) {
    devctx *dc = DC(nd);
    s64 base;
    switch (whence) {
    case SEEK_SET: base = 0; break;
    case SEEK_CUR: base = dc->pos; break;
    case SEEK_END: base = (s64)dc->dev->size_bytes; break;
    default: errno = EINVAL; return -1;
    }
    if (base + offset < 0) { errno = EINVAL; return -1; }
    dc->pos = base + offset;
    return dc->pos;
}

static s64 dev_pread(struct ntfs_device *nd, void *buf, s64 count, s64 offset) {
    devctx *dc = DC(nd);
    if (count < 0 || offset < 0) { errno = EINVAL; return -1; }
    uint64_t size = dc->dev->size_bytes;
    if ((uint64_t)offset >= size) return 0;
    if ((uint64_t)(offset + count) > size) count = (s64)(size - (uint64_t)offset);
    if (count == 0) return 0;
    int rc = cmfs_dev_pread(dc->dev, (uint64_t)offset, buf, (size_t)count);
    if (rc) { errno = -rc; return -1; }
    return count;
}

static s64 dev_pwrite(struct ntfs_device *nd, const void *buf, s64 count, s64 offset) {
    devctx *dc = DC(nd);
    if (NDevReadOnly(nd)) { errno = EROFS; return -1; }
    if (count < 0 || offset < 0) { errno = EINVAL; return -1; }
    if (count == 0) return 0;
    if ((uint64_t)(offset + count) > dc->dev->size_bytes) { errno = ENOSPC; return -1; }
    int rc = cmfs_dev_pwrite(dc->dev, (uint64_t)offset, buf, (size_t)count);
    if (rc) { dc->io_error = 1; errno = -rc; return -1; }
    NDevSetDirty(nd);
    return count;
}

static s64 dev_read(struct ntfs_device *nd, void *buf, s64 count) {
    s64 n = dev_pread(nd, buf, count, DC(nd)->pos);
    if (n > 0) DC(nd)->pos += n;
    return n;
}

static s64 dev_write(struct ntfs_device *nd, const void *buf, s64 count) {
    s64 n = dev_pwrite(nd, buf, count, DC(nd)->pos);
    if (n > 0) DC(nd)->pos += n;
    return n;
}

static int dev_sync(struct ntfs_device *nd) {
    if (NDevReadOnly(nd)) return 0;
    int rc = cmfs_dev_flush(DC(nd)->dev);
    if (rc) { DC(nd)->io_error = 1; errno = -rc; return -1; }
    NDevClearDirty(nd);
    return 0;
}

static int dev_stat(struct ntfs_device *nd, struct stat *st) {
    memset(st, 0, sizeof *st);
    st->st_mode = S_IFBLK | 0600;
    st->st_size = (off_t)DC(nd)->dev->size_bytes;
    st->st_blksize = (blksize_t)(DC(nd)->dev->sector_size ? DC(nd)->dev->sector_size : 512);
    return 0;
}

/* device.c asks for DKIOCGETBLOCKSIZE / DKIOCGETBLOCKCOUNT on macOS (no BLK* ioctls here). */
static int dev_ioctl(struct ntfs_device *nd, unsigned long request, void *argp) {
    const cmfs_device *d = DC(nd)->dev;
    uint32_t ss = d->sector_size ? d->sector_size : 512;
    switch (request) {
    case DKIOCGETBLOCKSIZE: *(uint32_t *)argp = ss; return 0;
    case DKIOCGETBLOCKCOUNT: *(uint64_t *)argp = d->size_bytes / ss; return 0;
    default: errno = ENOTTY; return -1;
    }
}

static struct ntfs_device_operations cmfs_ntfs_dev_ops = {
    .open = dev_open, .close = dev_close, .seek = dev_seek, .read = dev_read, .write = dev_write,
    .pread = dev_pread, .pwrite = dev_pwrite, .sync = dev_sync, .stat = dev_stat, .ioctl = dev_ioctl,
};

/* Mounts with libntfs-3g. rdonly: NTFS_MNT_RDONLY (no hibernation/journal checks, no writes).
 * Otherwise plain NTFS_MNT_NONE: ntfs-3g refuses an unclean or hibernated volume itself
 * (EPERM / EOPNOTSUPP), on top of our own assessment. */
static int open_ntfs(const cmfs_device *dev, int rdonly, ntfs_volume **out, devctx **dc_out) {
    quiet_library();
    *out = NULL;
    *dc_out = NULL;
    devctx *dc = calloc(1, sizeof *dc);
    if (!dc) return -ENOMEM;
    dc->dev = dev;
    struct ntfs_device *nd = ntfs_device_alloc("crossmount", 0, &cmfs_ntfs_dev_ops, dc);
    if (!nd) { free(dc); return -ENOMEM; }
    errno = 0;
    ntfs_volume *vol = ntfs_device_mount(nd, rdonly ? NTFS_MNT_RDONLY : NTFS_MNT_NONE);
    if (!vol) {
        int rc = neg_errno(EIO);
        ntfs_device_free(nd);
        free(dc);
        return rc;
    }
    if (!rdonly && NVolReadOnly(vol)) {
        ntfs_umount(vol, FALSE);
        free(dc);
        return -EROFS;
    }
    ntfs_create_lru_caches(vol);
    vol->abs_mnt_point = "";
    /* Hide metafiles, show Windows-hidden files (the FSKit layer maps the hidden flag). */
    ntfs_set_shown_files(vol, FALSE, TRUE, FALSE);
    /* Never compress new files ("no NTFS compression writing"). */
    NVolClearCompression(vol);
    *out = vol;
    *dc_out = dc;
    return 0;
}

static void close_ntfs(ntfs_volume *vol, devctx *dc) {
    if (vol) ntfs_umount(vol, FALSE);
    free(dc);
}

/* ---------------------------------------------------------------------------------------
 * Volume state
 * ------------------------------------------------------------------------------------- */

typedef struct ofile {
    u64 ino;          /* 0 = free slot */
    ntfs_inode *ni;
    ntfs_attr *na;    /* unnamed $DATA */
    u64 stamp;        /* LRU clock */
    u64 unsynced;     /* bytes written since the MFT record was last written back */
} ofile;

typedef struct ntfs_priv {
    ntfs_volume *vol;
    devctx *dc;
    int rw;
    int marked_dirty;  /* we set VOLUME_IS_DIRTY on disk */
    le16 orig_flags;   /* volume flags as found at mount */
    ofile of[OF_MAX];
    u64 clock;
    u64 tmp_seq;
} ntfs_priv;

static ntfs_priv *P(cmfs_volume *v) { return (ntfs_priv *)v->priv; }

/* Before the first change: mark the volume dirty on disk and make that durable. */
static int begin_write(ntfs_priv *p) {
    if (!p->rw) return -EROFS;
    if (p->marked_dirty) return 0;
    if (ntfs_volume_write_flags(p->vol, p->vol->flags | VOLUME_IS_DIRTY)) return neg_errno(EIO);
    int rc = cmfs_dev_flush(p->dc->dev);
    if (rc) return rc;
    p->marked_dirty = 1;
    return 0;
}

/* ---- open-file cache ---------------------------------------------------------------- */

static ofile *of_find(ntfs_priv *p, u64 ino) {
    for (int i = 0; i < OF_MAX; i++)
        if (p->of[i].ino == ino) return &p->of[i];
    return NULL;
}

static int of_holds(ntfs_priv *p, ntfs_inode *ni) {
    for (int i = 0; i < OF_MAX; i++)
        if (p->of[i].ino && p->of[i].ni == ni) return 1;
    return 0;
}

static int of_close_slot(ntfs_priv *p, ofile *o) {
    int rc = 0;
    if (!o->ino) return 0;
    if (o->na) ntfs_attr_close(o->na);
    if (ntfs_inode_close(o->ni)) rc = neg_errno(EIO);
    memset(o, 0, sizeof *o);
    (void)p;
    return rc;
}

/* Writes back and closes the cached copy of ino, if any. Call before any operation that
 * could make libntfs-3g open ino by itself, and before opening any directory. */
static int of_evict(ntfs_priv *p, u64 ino) {
    ofile *o = of_find(p, ino);
    return o ? of_close_slot(p, o) : 0;
}

static int of_evict_all(ntfs_priv *p) {
    int rc = 0;
    for (int i = 0; i < OF_MAX; i++) {
        int r = of_close_slot(p, &p->of[i]);
        if (r && !rc) rc = r;
    }
    return rc;
}

static int of_sync_all(ntfs_priv *p) {
    int rc = 0;
    for (int i = 0; i < OF_MAX; i++) {
        ofile *o = &p->of[i];
        if (!o->ino) continue;
        if ((NInoDirty(o->ni) || NInoAttrListDirty(o->ni) || NInoFileNameDirty(o->ni)) && ntfs_inode_sync(o->ni)) {
            if (!rc) rc = neg_errno(EIO);
        } else {
            o->unsynced = 0;
        }
    }
    return rc;
}

/* ---- inode access ------------------------------------------------------------------- */

/* Opens an inode, or returns the cached copy. Pair with ino_put. */
static int ino_get(ntfs_priv *p, cmfs_ino ino, ntfs_inode **out) {
    *out = NULL;
    if (!ino_reachable(ino)) return -ENOENT;
    ofile *o = of_find(p, ino);
    if (o) {
        o->stamp = ++p->clock;
        *out = o->ni;
        return 0;
    }
    errno = 0;
    ntfs_inode *ni = ntfs_inode_open(p->vol, (MFT_REF)ino);
    if (!ni) return neg_errno(EIO) == -ENOENT ? -ENOENT : neg_errno(EIO);
    if (ni->mrec->base_mft_record) { /* an extent record, not a file */
        ntfs_inode_close(ni);
        return -ENOENT;
    }
    *out = ni;
    return 0;
}

static int ino_put(ntfs_priv *p, ntfs_inode *ni) {
    if (!ni || of_holds(p, ni)) return 0;
    return ntfs_inode_close(ni) ? neg_errno(EIO) : 0;
}

static int is_dir(ntfs_inode *ni) { return (ni->mrec->flags & MFT_RECORD_IS_DIRECTORY) != 0; }

static le32 reparse_tag(ntfs_inode *ni) {
    s64 size = 0;
    le32 tag = const_cpu_to_le32(0);
    REPARSE_POINT *rp = ntfs_attr_readall(ni, AT_REPARSE_POINT, NULL, 0, &size);
    if (rp && size >= (s64)sizeof(le32)) tag = rp->reparse_tag;
    free(rp);
    return tag;
}

/* OneDrive-style cloud placeholders keep the data in $DATA when they are hydrated. */
static int cloud_tag(le32 tag) {
    return (le32_to_cpu(tag) & 0xffff0fffu) == 0x9000001au;
}

#define FILE_ATTR_RECALL_ON_OPEN        const_cpu_to_le32(0x00040000)
#define FILE_ATTR_RECALL_ON_DATA_ACCESS const_cpu_to_le32(0x00400000)

static uint32_t ni_type(ntfs_inode *ni) {
    if (ni->flags & FILE_ATTR_REPARSE_POINT) {
        if (ntfs_possible_symlink(ni)) return CMFS_T_SYMLINK;
        return is_dir(ni) ? CMFS_T_DIR : CMFS_T_FILE;
    }
    if (is_dir(ni)) return CMFS_T_DIR;
    if (ni->flags & FILE_ATTR_SYSTEM) {
        /* Interix special files, the way ntfs-3g creates and reads them. */
        switch (ntfs_interix_types(ni)) {
        case NTFS_DT_LNK: return CMFS_T_SYMLINK;
        case NTFS_DT_FIFO: return CMFS_T_FIFO;
        case NTFS_DT_SOCK: return CMFS_T_SOCK;
        case NTFS_DT_CHR: return CMFS_T_CHR;
        case NTFS_DT_BLK: return CMFS_T_BLK;
        default: return CMFS_T_FILE;
        }
    }
    return CMFS_T_FILE;
}

static uint32_t dt_to_type(unsigned dt) {
    switch (dt) {
    case NTFS_DT_DIR: return CMFS_T_DIR;
    case NTFS_DT_REG: return CMFS_T_FILE;
    case NTFS_DT_LNK: return CMFS_T_SYMLINK;
    case NTFS_DT_FIFO: return CMFS_T_FIFO;
    case NTFS_DT_SOCK: return CMFS_T_SOCK;
    case NTFS_DT_CHR: return CMFS_T_CHR;
    case NTFS_DT_BLK: return CMFS_T_BLK;
    default: return CMFS_T_UNKNOWN;
    }
}

/* Number of names, not counting DOS 8.3 aliases. */
static uint32_t name_count(ntfs_inode *ni) {
    ntfs_attr_search_ctx *ctx = ntfs_attr_get_search_ctx(ni, NULL);
    if (!ctx) return 1;
    uint32_t n = 0;
    while (!ntfs_attr_lookup(AT_FILE_NAME, AT_UNNAMED, 0, CASE_SENSITIVE, 0, NULL, 0, ctx)) {
        FILE_NAME_ATTR *fn = (FILE_NAME_ATTR *)((u8 *)ctx->attr + le16_to_cpu(ctx->attr->value_offset));
        if (fn->file_name_type != FILE_NAME_DOS) n++;
    }
    ntfs_attr_put_search_ctx(ctx);
    return n ? n : 1;
}

/* Parent directory of ni (through its first non-DOS name), or 0. */
static u64 parent_of(ntfs_inode *ni) {
    ntfs_attr_search_ctx *ctx = ntfs_attr_get_search_ctx(ni, NULL);
    if (!ctx) return 0;
    u64 parent = 0;
    while (!ntfs_attr_lookup(AT_FILE_NAME, AT_UNNAMED, 0, CASE_SENSITIVE, 0, NULL, 0, ctx)) {
        FILE_NAME_ATTR *fn = (FILE_NAME_ATTR *)((u8 *)ctx->attr + le16_to_cpu(ctx->attr->value_offset));
        parent = MREF_LE(fn->parent_directory);
        if (fn->file_name_type != FILE_NAME_DOS) break;
    }
    ntfs_attr_put_search_ctx(ctx);
    return parent;
}

/* ---- symlinks ----------------------------------------------------------------------- */

/* Interix symlink (what ntfs-3g creates): a system file whose data is "IntxLNK" + UTF-16. */
static int intx_target(ntfs_inode *ni, char **out) {
    *out = NULL;
    ntfs_attr *na = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
    if (!na) return neg_errno(EIO);
    s64 size = na->data_size;
    int rc = 0;
    INTX_FILE *ix = NULL;
    if (size <= (s64)sizeof(INTX_FILE_TYPES) || size > (s64)sizeof(INTX_FILE_TYPES) + 2 * 4096) { rc = -EINVAL; goto out; }
    ix = malloc((size_t)size);
    if (!ix) { rc = -ENOMEM; goto out; }
    if (ntfs_attr_pread(na, 0, size, ix) != size) { rc = neg_errno(EIO); goto out; }
    if (ix->magic != INTX_SYMBOLIC_LINK) { rc = -EINVAL; goto out; }
    int n = (int)((size - (s64)offsetof(INTX_FILE, target)) / 2);
    char *s = malloc((size_t)n * 3 + 1);
    if (!s) { rc = -ENOMEM; goto out; }
    rc = cmfs_ntfs_name_decode((const uint16_t *)ix->target, n, 0, s, (size_t)n * 3 + 1, NULL);
    if (rc) { free(s); goto out; }
    *out = s;
out:
    free(ix);
    ntfs_attr_close(na);
    return rc;
}

/* Windows symlink, junction or WSL symlink through ntfs-3g's reparse code. Targets that
 * ntfs-3g resolves on this volume come back as "/path/from/the/volume/root"; turn those into
 * a path relative to the link so they work wherever the volume is mounted. */
static int reparse_target(ntfs_priv *p, ntfs_inode *ni, char **out) {
    *out = NULL;
    errno = 0;
    char *t = ntfs_make_symlink(ni, "");
    if (!t) {
        if (errno == EOPNOTSUPP) {
            char buf[64];
            snprintf(buf, sizeof buf, "#unsupported-reparse-tag-%08x", (unsigned)le32_to_cpu(reparse_tag(ni)));
            *out = strdup(buf);
            return *out ? 0 : -ENOMEM;
        }
        return neg_errno(EIO);
    }
    if (t[0] == '/' && strncmp(t, "/.NTFS-3G/", 10) != 0) {
        int depth = 0;
        u64 cur = parent_of(ni);
        while (cur && cur != FILE_root && depth < 512) {
            ntfs_inode *d = ntfs_inode_open(p->vol, (MFT_REF)cur);
            if (!d) break;
            u64 up = parent_of(d);
            ntfs_inode_close(d);
            if (up == cur) break;
            cur = up;
            depth++;
        }
        const char *rest = t + 1;
        size_t need = (size_t)depth * 3 + strlen(rest) + 2;
        char *r = malloc(need);
        if (!r) { free(t); return -ENOMEM; }
        r[0] = 0;
        for (int i = 0; i < depth; i++) strcat(r, "../");
        strcat(r, *rest ? rest : ".");
        free(t);
        t = r;
    }
    *out = t;
    return 0;
}

/* Target of the symlink ino (malloc'd UTF-8). Resolving a Windows link opens arbitrary
 * inodes inside libntfs-3g, so the open-file cache is written back and emptied first. */
static int symlink_target(ntfs_priv *p, cmfs_ino ino, char **out) {
    ntfs_inode *ni;
    int rc = ino_get(p, ino, &ni);
    if (rc) return rc;
    if (ni->flags & FILE_ATTR_REPARSE_POINT) {
        ino_put(p, ni);
        rc = of_evict_all(p);
        if (rc) return rc;
        rc = ino_get(p, ino, &ni);
        if (rc) return rc;
        rc = reparse_target(p, ni, out);
    } else if (ni_type(ni) == CMFS_T_SYMLINK) {
        rc = intx_target(ni, out);
    } else {
        rc = -EINVAL;
    }
    int crc = ino_put(p, ni);
    if (!rc && crc) { free(*out); *out = NULL; rc = crc; }
    return rc;
}

/* ---- attributes --------------------------------------------------------------------- */

static void fill_attr(ntfs_inode *ni, uint32_t type, cmfs_attr *out) {
    memset(out, 0, sizeof *out);
    out->ino = ni->mft_no;
    out->type = type;
    switch (type) {
    case CMFS_T_DIR: out->mode = 0755; break;
    case CMFS_T_SYMLINK: out->mode = 0777; break;
    default: out->mode = 0644; break;
    }
    if ((ni->flags & FILE_ATTR_READONLY) && type != CMFS_T_SYMLINK) out->mode &= ~0222u;
    out->nlink = type == CMFS_T_DIR ? 1 : name_count(ni);
    out->uid = NTFS_UID;
    out->gid = NTFS_GID;
    uint32_t f = 0;
    if (ni->flags & FILE_ATTR_HIDDEN) f |= CMFS_FLAG_HIDDEN;
    if (ni->flags & FILE_ATTR_READONLY) f |= CMFS_FLAG_READONLY;
    if (ni->flags & FILE_ATTR_SYSTEM) f |= CMFS_FLAG_SYSTEM;
    if (ni->flags & FILE_ATTR_ARCHIVE) f |= CMFS_FLAG_ARCHIVE;
    if (ni->flags & FILE_ATTR_COMPRESSED) f |= CMFS_FLAG_COMPRESSED;
    if (ni->flags & FILE_ATTR_ENCRYPTED) f |= CMFS_FLAG_ENCRYPTED;
    if (ni->flags & FILE_ATTR_SPARSE_FILE) f |= CMFS_FLAG_SPARSE;
    out->flags = f;
    if (type == CMFS_T_DIR) {
        ntfs_attr *na = ntfs_attr_open(ni, AT_INDEX_ALLOCATION, NTFS_INDEX_I30, 4);
        if (na) {
            out->size = (uint64_t)na->data_size;
            out->alloc_size = (uint64_t)na->allocated_size;
            ntfs_attr_close(na);
        }
    } else if (type == CMFS_T_FILE) {
        out->size = (uint64_t)ni->data_size;
        out->alloc_size = (uint64_t)ni->allocated_size;
    } else {
        out->alloc_size = (uint64_t)ni->allocated_size;
    }
    out->generation = le16_to_cpu(ni->mrec->sequence_number);
    out->atime = nt2ts(ni->last_access_time);
    out->mtime = nt2ts(ni->last_data_change_time);
    out->ctime = nt2ts(ni->last_mft_change_time);
    out->btime = nt2ts(ni->creation_time);
}

/* getattr on an open inode; closes it (ino_put). */
static int attr_and_put(ntfs_priv *p, ntfs_inode *ni, cmfs_attr *out) {
    uint32_t type = ni_type(ni);
    fill_attr(ni, type, out);
    cmfs_ino ino = ni->mft_no;
    int rc = ino_put(p, ni);
    if (rc) return rc;
    if (type == CMFS_T_SYMLINK) {
        char *t = NULL;
        if (symlink_target(p, ino, &t) == 0) {
            out->size = strlen(t);
            free(t);
        }
    }
    return 0;
}

static int ntfs_be_getattr(cmfs_volume *v, cmfs_ino ino, cmfs_attr *out) {
    ntfs_inode *ni;
    int rc = ino_get(P(v), ino, &ni);
    if (rc) return rc;
    return attr_and_put(P(v), ni, out);
}

/* ---- names and lookup --------------------------------------------------------------- */

static u64 lookup_name(ntfs_volume *vol, ntfs_inode *dir, const uint16_t *u, int ulen, int ignore_case) {
    if (ignore_case) NVolClearCaseSensitive(vol);
    errno = 0;
    u64 m = ntfs_inode_lookup_by_name(dir, (const ntfschar *)u, ulen);
    if (ignore_case) NVolSetCaseSensitive(vol);
    return m;
}

/* The name of child (one of its FILE_NAME attributes in dir) that matches u: exact first,
 * then ignoring case (a non-DOS name first). Copied to stored (255 units). */
static int stored_name(ntfs_priv *p, u64 dir, u64 child, const uint16_t *u, int ulen,
                       uint16_t *stored, int *slen) {
    ntfs_inode *ni;
    int rc = ino_get(p, child, &ni);
    if (rc) return rc;
    ntfs_attr_search_ctx *ctx = ntfs_attr_get_search_ctx(ni, NULL);
    if (!ctx) { ino_put(p, ni); return -ENOMEM; }
    int best = 0; /* 3 exact, 2 icase non-DOS, 1 icase DOS */
    while (!ntfs_attr_lookup(AT_FILE_NAME, AT_UNNAMED, 0, CASE_SENSITIVE, 0, NULL, 0, ctx)) {
        FILE_NAME_ATTR *fn = (FILE_NAME_ATTR *)((u8 *)ctx->attr + le16_to_cpu(ctx->attr->value_offset));
        if (MREF_LE(fn->parent_directory) != dir) continue;
        int score = 0;
        if (fn->file_name_length == ulen && !memcmp(fn->file_name, u, (size_t)ulen * 2)) score = 3;
        else if (ntfs_names_are_equal(fn->file_name, fn->file_name_length, (const ntfschar *)u, (size_t)ulen,
                                      IGNORE_CASE, p->vol->upcase, p->vol->upcase_len))
            score = fn->file_name_type == FILE_NAME_DOS ? 1 : 2;
        if (score > best) {
            best = score;
            memcpy(stored, fn->file_name, (size_t)fn->file_name_length * 2);
            *slen = fn->file_name_length;
        }
        if (best == 3) break;
    }
    ntfs_attr_put_search_ctx(ctx);
    ino_put(p, ni);
    return best ? 0 : -ENOENT;
}

/* Finds name in the open directory dir: the SFM-mapped spelling first, exact case then any
 * case; then the unmapped spelling (names written by other POSIX tools). Returns the inode
 * and, if stored is not NULL, the name exactly as it is on disk. */
static int find_child(ntfs_priv *p, ntfs_inode *dir, const char *name, size_t len,
                      u64 *child, uint16_t *stored, int *slen) {
    uint16_t *u = NULL;
    int ulen = 0;
    int rc = -ENOENT;
    for (int pass = 0; pass < 2 && rc == -ENOENT; pass++) {
        int flags = pass == 0 ? (NM_SFM | NM_TRAILING) : 0;
        uint16_t *cand = NULL;
        int clen = 0;
        int erc = cmfs_ntfs_name_encode(name, len, flags, &cand, &clen);
        if (erc) { rc = erc == -ENAMETOOLONG ? -ENAMETOOLONG : -ENOENT; break; }
        if (pass == 1 && u && clen == ulen && !memcmp(cand, u, (size_t)clen * 2)) { free(cand); break; }
        free(u);
        u = cand;
        ulen = clen;
        for (int ic = 0; ic < 2; ic++) {
            u64 m = lookup_name(p->vol, dir, u, ulen, ic);
            if (m == (u64)-1) {
                if (errno != ENOENT && errno != 0) { rc = neg_errno(EIO); goto out; }
                continue;
            }
            m = MREF(m);
            if (!ino_reachable(m)) continue;
            *child = m;
            rc = 0;
            if (stored) rc = stored_name(p, dir->mft_no, m, u, ulen, stored, slen);
            goto out;
        }
    }
out:
    free(u);
    return rc;
}

static int ntfs_be_lookup(cmfs_volume *v, cmfs_ino dirino, const char *name, size_t len, cmfs_attr *out) {
    ntfs_priv *p = P(v);
    ntfs_inode *dir;
    int rc = ino_get(p, dirino, &dir);
    if (rc) return rc;
    if (!is_dir(dir)) { ino_put(p, dir); return -ENOTDIR; }
    u64 child = 0;
    rc = find_child(p, dir, name, len, &child, NULL, NULL);
    int crc = ino_put(p, dir);
    if (rc) return rc;
    if (crc) return crc;
    return ntfs_be_getattr(v, child, out);
}

/* ---- readdir ------------------------------------------------------------------------ */

typedef struct rd_ctx {
    ntfs_priv *p;
    cmfs_readdir_cb cb;
    void *ctx;
    u64 dir;
    int have_prev;
    int stopped;
    char prev_name[NAME_BUF];
    size_t prev_len;
    u64 prev_ino;
    uint32_t prev_type;
    u64 prev_cookie;
} rd_ctx;

static int rd_filldir(void *dirent, const ntfschar *name, const int name_len, const int name_type,
                      const s64 pos, const MFT_REF mref, const unsigned dt_type) {
    rd_ctx *r = dirent;
    if (name_type == FILE_NAME_DOS) return 0;
    if (pos < 2 && name_len <= 2 && name[0] == const_cpu_to_le16('.')) return 0; /* "." and ".." */
    u64 m = MREF(mref);
    if (!ino_reachable(m) || m == FILE_root) return 0;

    uint32_t type = dt_to_type(dt_type);
    int need_inode = type == CMFS_T_UNKNOWN || dt_type == NTFS_DT_REPARSE;
    /* $-prefixed system items at the root ($Recycle.Bin and friends) stay hidden. */
    int dollar_root = r->dir == FILE_root && name[0] == const_cpu_to_le16('$');
    if (need_inode || dollar_root) {
        ntfs_inode *ni;
        if (ino_get(r->p, m, &ni) == 0) {
            int hide = dollar_root && (ni->flags & FILE_ATTR_SYSTEM);
            if (need_inode) type = ni_type(ni);
            ino_put(r->p, ni);
            if (hide) return 0;
        } else if (need_inode) {
            type = CMFS_T_FILE;
        }
    }

    char buf[NAME_BUF];
    size_t blen = 0;
    if (cmfs_name_from_ntfs((const uint16_t *)name, name_len, buf, sizeof buf, &blen)) return 0;

    if (r->have_prev) {
        if (r->cb(r->ctx, r->prev_name, r->prev_len, r->prev_ino, r->prev_type, r->prev_cookie, (uint64_t)pos)) {
            r->stopped = 1;
            return -1;
        }
    }
    memcpy(r->prev_name, buf, blen + 1);
    r->prev_len = blen;
    r->prev_ino = m;
    r->prev_type = type;
    r->prev_cookie = (u64)pos;
    r->have_prev = 1;
    return 0;
}

static int ntfs_be_readdir(cmfs_volume *v, cmfs_ino dirino, uint64_t cookie, cmfs_readdir_cb cb, void *ctx) {
    ntfs_priv *p = P(v);
    if (cookie >= COOKIE_END) return 0;
    ntfs_inode *dir;
    int rc = ino_get(p, dirino, &dir);
    if (rc) return rc;
    if (!is_dir(dir)) { ino_put(p, dir); return -ENOTDIR; }
    rd_ctx *r = calloc(1, sizeof *r);
    if (!r) { ino_put(p, dir); return -ENOMEM; }
    r->p = p;
    r->cb = cb;
    r->ctx = ctx;
    r->dir = dirino;
    s64 pos = (s64)cookie;
    errno = 0;
    int lrc = ntfs_readdir(dir, &pos, r, rd_filldir);
    if (lrc && !r->stopped) rc = neg_errno(EIO);
    if (!rc && !r->stopped && r->have_prev)
        (void)r->cb(r->ctx, r->prev_name, r->prev_len, r->prev_ino, r->prev_type, r->prev_cookie, COOKIE_END);
    free(r);
    int crc = ino_put(p, dir);
    return rc ? rc : crc;
}

/* ---- create ------------------------------------------------------------------------- */

static void set_archive(ntfs_inode *ni) {
    if (!(ni->flags & FILE_ATTR_ARCHIVE)) {
        ni->flags |= FILE_ATTR_ARCHIVE;
        NInoSetDirty(ni);
        NInoFileNameSetDirty(ni);
    }
}

/* Opens dirino for a change: must be a directory, not a reparse point, not $Extend. */
static int dir_for_change(ntfs_priv *p, cmfs_ino dirino, ntfs_inode **out) {
    int rc = ino_get(p, dirino, out);
    if (rc) return rc;
    if (!is_dir(*out)) { ino_put(p, *out); return -ENOTDIR; }
    if ((*out)->flags & FILE_ATTR_REPARSE_POINT) { ino_put(p, *out); return -EOPNOTSUPP; }
    return 0;
}

enum { MK_FILE, MK_DIR, MK_SYMLINK };

static int make_item(cmfs_volume *v, cmfs_ino dirino, const char *name, size_t len, int kind, uint32_t mode,
                     const char *target, size_t targetlen, cmfs_attr *out) {
    ntfs_priv *p = P(v);
    uint16_t *u = NULL, *ut = NULL;
    int ulen = 0, utlen = 0;
    int rc = cmfs_name_to_ntfs(name, len, &u, &ulen);
    if (rc) return rc;
    if (kind == MK_SYMLINK) {
        rc = cmfs_ntfs_name_encode(target, targetlen, NM_NOLIMIT, &ut, &utlen);
        if (rc) { free(u); return rc; }
    }
    ntfs_inode *dir = NULL, *ni = NULL;
    rc = dir_for_change(p, dirino, &dir);
    if (rc) goto out;
    u64 existing;
    rc = find_child(p, dir, name, len, &existing, NULL, NULL);
    if (rc == 0) { rc = -EEXIST; goto out; }
    if (rc != -ENOENT) goto out;
    rc = begin_write(p);
    if (rc) goto out;
    errno = 0;
    switch (kind) {
    case MK_DIR: ni = ntfs_create(dir, const_cpu_to_le32(0), (const ntfschar *)u, (u8)ulen, S_IFDIR); break;
    case MK_SYMLINK:
        ni = ntfs_create_symlink(dir, const_cpu_to_le32(0), (const ntfschar *)u, (u8)ulen, (const ntfschar *)ut, utlen);
        break;
    default: ni = ntfs_create(dir, const_cpu_to_le32(0), (const ntfschar *)u, (u8)ulen, S_IFREG); break;
    }
    if (!ni) { rc = neg_errno(EIO); goto out; }
    set_archive(ni);
    if (kind == MK_FILE && !(mode & 0200)) ni->flags |= FILE_ATTR_READONLY;
    NInoSetDirty(ni);
    uint32_t type = kind == MK_DIR ? CMFS_T_DIR : kind == MK_SYMLINK ? CMFS_T_SYMLINK : CMFS_T_FILE;
    if (out) {
        fill_attr(ni, type, out);
        if (kind == MK_SYMLINK) out->size = targetlen;
    }
    /* Closing the new inode updates its entry in dir: pass dir so it is not opened twice. */
    if (ntfs_inode_close_in_dir(ni, dir)) rc = neg_errno(EIO);
    ni = NULL;
    ntfs_inode_update_times(dir, NTFS_UPDATE_MCTIME);
out:
    if (dir) {
        int crc = ino_put(p, dir);
        if (!rc) rc = crc;
    }
    free(u);
    free(ut);
    return rc;
}

static int ntfs_be_create(cmfs_volume *v, cmfs_ino dir, const char *name, size_t len, uint32_t mode, cmfs_attr *out) {
    return make_item(v, dir, name, len, MK_FILE, mode, NULL, 0, out);
}

static int ntfs_be_mkdir(cmfs_volume *v, cmfs_ino dir, const char *name, size_t len, uint32_t mode, cmfs_attr *out) {
    return make_item(v, dir, name, len, MK_DIR, mode, NULL, 0, out);
}

static int ntfs_be_symlink(cmfs_volume *v, cmfs_ino dir, const char *name, size_t len, const char *target,
                           size_t targetlen, cmfs_attr *out) {
    return make_item(v, dir, name, len, MK_SYMLINK, 0777, target, targetlen, out);
}

/* ---- link / unlink / rename --------------------------------------------------------- */

/* Adds the name u in dirino for ino. */
static int do_link(ntfs_priv *p, u64 ino, u64 dirino, const uint16_t *u, int ulen) {
    ntfs_inode *ni = NULL, *dir = NULL;
    int rc = ino_get(p, ino, &ni);
    if (rc) return rc;
    rc = dir_for_change(p, dirino, &dir);
    if (rc) { ino_put(p, ni); return rc; }
    errno = 0;
    if (ntfs_link(ni, dir, (const ntfschar *)u, (u8)ulen)) {
        rc = neg_errno(EIO);
    } else {
        set_archive(ni);
        ntfs_inode_update_times(ni, NTFS_UPDATE_CTIME);
        ntfs_inode_update_times(dir, NTFS_UPDATE_MCTIME);
    }
    /* dir first: ni's sync updates its entry in dir, which must be on disk by then. */
    int c1 = ino_put(p, dir);
    int c2 = ino_put(p, ni);
    return rc ? rc : c1 ? c1 : c2;
}

/* Removes the name u (exactly as stored) of ino from dirino. */
static int do_delete(ntfs_priv *p, u64 ino, u64 dirino, const uint16_t *u, int ulen) {
    int rc = of_evict(p, ino);
    if (rc) return rc;
    ntfs_inode *ni = NULL, *dir = NULL;
    rc = ino_get(p, ino, &ni);
    if (rc) return rc;
    rc = dir_for_change(p, dirino, &dir);
    if (rc) { ino_put(p, ni); return rc; }
    errno = 0;
    /* ntfs_delete always closes both inodes. */
    if (ntfs_delete(p->vol, NULL, ni, dir, (const ntfschar *)u, (u8)ulen)) return neg_errno(EIO);
    return 0;
}

typedef struct entry {
    u64 ino;
    uint16_t name[256];
    int len;
} entry;

/* Resolves name in dirino to an inode and its stored spelling. */
static int resolve_entry(ntfs_priv *p, cmfs_ino dirino, const char *name, size_t len, entry *e) {
    ntfs_inode *dir;
    int rc = ino_get(p, dirino, &dir);
    if (rc) return rc;
    if (!is_dir(dir)) { ino_put(p, dir); return -ENOTDIR; }
    rc = find_child(p, dir, name, len, &e->ino, e->name, &e->len);
    int crc = ino_put(p, dir);
    return rc ? rc : crc;
}

static int ntfs_be_link(cmfs_volume *v, cmfs_ino ino, cmfs_ino dirino, const char *name, size_t len, cmfs_attr *out) {
    ntfs_priv *p = P(v);
    uint16_t *u = NULL;
    int ulen = 0;
    int rc = cmfs_name_to_ntfs(name, len, &u, &ulen);
    if (rc) return rc;
    entry e;
    rc = resolve_entry(p, dirino, name, len, &e);
    if (rc == 0) { rc = -EEXIST; goto out; }
    if (rc != -ENOENT) goto out;
    rc = 0;
    ntfs_inode *ni;
    rc = ino_get(p, ino, &ni);
    if (rc) goto out;
    int dir = is_dir(ni);
    ino_put(p, ni);
    if (dir) { rc = -EPERM; goto out; }
    rc = begin_write(p);
    if (!rc) rc = of_evict(p, ino);
    if (!rc) rc = do_link(p, ino, dirino, u, ulen);
    if (!rc && out) rc = ntfs_be_getattr(v, ino, out);
out:
    free(u);
    return rc;
}

static int remove_entry(cmfs_volume *v, cmfs_ino dirino, const char *name, size_t len, int want_dir) {
    ntfs_priv *p = P(v);
    entry e;
    int rc = resolve_entry(p, dirino, name, len, &e);
    if (rc) return rc;
    ntfs_inode *ni;
    rc = ino_get(p, e.ino, &ni);
    if (rc) return rc;
    int dir = is_dir(ni) && !(ni->flags & FILE_ATTR_REPARSE_POINT && ntfs_possible_symlink(ni));
    if (want_dir && !dir) rc = -ENOTDIR;
    else if (!want_dir && dir) rc = -EPERM;
    else if (want_dir && ntfs_check_empty_dir(ni)) rc = errno == ENOTEMPTY ? -ENOTEMPTY : neg_errno(EIO);
    int crc = ino_put(p, ni);
    if (rc) return rc;
    if (crc) return crc;
    rc = begin_write(p);
    if (rc) return rc;
    return do_delete(p, e.ino, dirino, e.name, e.len);
}

static int ntfs_be_unlink(cmfs_volume *v, cmfs_ino dir, const char *name, size_t len) {
    return remove_entry(v, dir, name, len, 0);
}

static int ntfs_be_rmdir(cmfs_volume *v, cmfs_ino dir, const char *name, size_t len) {
    return remove_entry(v, dir, name, len, 1);
}

/* Is anc an ancestor of (or equal to) ino? */
static int is_ancestor(ntfs_priv *p, u64 anc, u64 ino) {
    u64 cur = ino;
    for (int guard = 0; guard < 4096; guard++) {
        if (cur == anc) return 1;
        if (cur == FILE_root || cur == 0) return 0;
        ntfs_inode *ni;
        if (ino_get(p, cur, &ni)) return 0;
        u64 up = parent_of(ni);
        ino_put(p, ni);
        if (up == cur) return 0;
        cur = up;
    }
    return 1; /* refuse rather than loop */
}

static int ntfs_be_rename(cmfs_volume *v, cmfs_ino srcdir, const char *srcname, size_t srclen,
                          cmfs_ino dstdir, const char *dstname, size_t dstlen) {
    ntfs_priv *p = P(v);
    entry src, dst;
    int rc = resolve_entry(p, srcdir, srcname, srclen, &src);
    if (rc) return rc;
    uint16_t *u = NULL;
    int ulen = 0;
    rc = cmfs_name_to_ntfs(dstname, dstlen, &u, &ulen);
    if (rc) return rc;
    int dst_exists = 0;
    rc = resolve_entry(p, dstdir, dstname, dstlen, &dst);
    if (rc == 0) dst_exists = 1;
    else if (rc != -ENOENT) goto out;
    rc = 0;

    ntfs_inode *ni;
    rc = ino_get(p, src.ino, &ni);
    if (rc) goto out;
    int src_dir = is_dir(ni);
    ino_put(p, ni);

    if (src_dir && dstdir != srcdir && is_ancestor(p, src.ino, dstdir)) { rc = -EINVAL; goto out; }

    if (dst_exists && dst.ino == src.ino) {
        /* Same inode. Only a case-only (or SFM-spelling) change of the same entry does anything. */
        if (srcdir == dstdir && src.len == dst.len && !memcmp(src.name, dst.name, (size_t)src.len * 2) &&
            !(ulen == src.len && !memcmp(u, src.name, (size_t)ulen * 2))) {
            rc = begin_write(p);
            if (!rc) rc = of_evict(p, src.ino);
            if (!rc) rc = do_link(p, src.ino, dstdir, u, ulen);
            if (!rc) {
                rc = do_delete(p, src.ino, srcdir, src.name, src.len);
                if (rc) do_delete(p, src.ino, dstdir, u, ulen);
            }
        }
        goto out;
    }

    if (!dst_exists) {
        rc = begin_write(p);
        if (!rc) rc = of_evict(p, src.ino);
        if (rc) goto out;
        rc = do_link(p, src.ino, dstdir, u, ulen);
        if (rc) goto out;
        rc = do_delete(p, src.ino, srcdir, src.name, src.len);
        if (rc) do_delete(p, src.ino, dstdir, u, ulen);
        goto out;
    }

    /* Replace an existing destination, keeping it reachable under a temporary name until the
     * source is in place (the same order ntfs-3g's FUSE driver uses). */
    rc = ino_get(p, dst.ino, &ni);
    if (rc) goto out;
    int dst_dir = is_dir(ni);
    int dst_empty = dst_dir ? ntfs_check_empty_dir(ni) == 0 : 1;
    ino_put(p, ni);
    if (src_dir && !dst_dir) { rc = -ENOTDIR; goto out; }
    if (!src_dir && dst_dir) { rc = -EISDIR; goto out; }
    if (dst_dir && !dst_empty) { rc = -ENOTEMPTY; goto out; }
    rc = begin_write(p);
    if (!rc) rc = of_evict(p, src.ino);
    if (!rc) rc = of_evict(p, dst.ino);
    if (rc) goto out;

    uint16_t *tmp = NULL;
    int tlen = 0;
    for (int tries = 0; tries < 100; tries++) {
        char tname[64];
        int n = snprintf(tname, sizeof tname, ".cmfs-rename-%llu", (unsigned long long)++p->tmp_seq);
        entry t;
        int r = resolve_entry(p, dstdir, tname, (size_t)n, &t);
        if (r == -ENOENT) { rc = cmfs_name_to_ntfs(tname, (size_t)n, &tmp, &tlen); break; }
        if (r) { rc = r; break; }
    }
    if (rc) goto out;
    if (!tmp) { rc = -EEXIST; goto out; }
    rc = do_link(p, dst.ino, dstdir, tmp, tlen);
    if (rc) { free(tmp); goto out; }
    rc = do_delete(p, dst.ino, dstdir, dst.name, dst.len);
    if (rc) { do_delete(p, dst.ino, dstdir, tmp, tlen); free(tmp); goto out; }
    rc = do_link(p, src.ino, dstdir, u, ulen);
    if (rc) {
        if (do_link(p, dst.ino, dstdir, dst.name, dst.len) == 0) do_delete(p, dst.ino, dstdir, tmp, tlen);
        free(tmp);
        goto out;
    }
    rc = do_delete(p, src.ino, srcdir, src.name, src.len);
    if (rc) {
        if (do_delete(p, src.ino, dstdir, u, ulen) == 0 && do_link(p, dst.ino, dstdir, dst.name, dst.len) == 0)
            do_delete(p, dst.ino, dstdir, tmp, tlen);
        free(tmp);
        goto out;
    }
    rc = do_delete(p, dst.ino, dstdir, tmp, tlen);
    free(tmp);
out:
    free(u);
    return rc;
}

static int ntfs_be_readlink(cmfs_volume *v, cmfs_ino ino, char *buf, size_t size, size_t *len) {
    char *t = NULL;
    int rc = symlink_target(P(v), ino, &t);
    if (rc) return rc;
    size_t n = strlen(t);
    if (n > size) { free(t); return -ERANGE; }
    memcpy(buf, t, n);
    if (n < size) buf[n] = 0;
    *len = n;
    free(t);
    return 0;
}

/* ---- file data ---------------------------------------------------------------------- */

typedef struct dfile {
    ntfs_inode *ni;
    ntfs_attr *na;
    ofile *cached; /* NULL: close after use */
} dfile;

static int data_open(ntfs_priv *p, cmfs_ino ino, int forwrite, dfile *f) {
    memset(f, 0, sizeof *f);
    ofile *o = of_find(p, ino);
    if (o) {
        o->stamp = ++p->clock;
        f->ni = o->ni;
        f->na = o->na;
        f->cached = o;
        return 0;
    }
    ntfs_inode *ni;
    int rc = ino_get(p, ino, &ni);
    if (rc) return rc;
    if (is_dir(ni) && !(ni->flags & FILE_ATTR_REPARSE_POINT)) { ino_put(p, ni); return -EISDIR; }
    if (ni->flags & FILE_ATTR_ENCRYPTED) { ino_put(p, ni); return -EACCES; }
    if (ni->flags & FILE_ATTR_REPARSE_POINT) {
        le32 tag = reparse_tag(ni);
        int offline = (ni->flags & (FILE_ATTR_OFFLINE | FILE_ATTR_RECALL_ON_OPEN | FILE_ATTR_RECALL_ON_DATA_ACCESS)) != 0;
        if (forwrite || !cloud_tag(tag) || offline || is_dir(ni)) { ino_put(p, ni); return -EOPNOTSUPP; }
    }
    errno = 0;
    ntfs_attr *na = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
    if (!na) { rc = neg_errno(EIO); ino_put(p, ni); return rc; }
    f->ni = ni;
    f->na = na;
    int cacheable = ino >= FILE_first_user &&
                    !(ni->flags & (FILE_ATTR_SYSTEM | FILE_ATTR_REPARSE_POINT | FILE_ATTR_ENCRYPTED));
    if (!cacheable) return 0;
    ofile *slot = NULL;
    for (int i = 0; i < OF_MAX; i++) {
        if (!p->of[i].ino) { slot = &p->of[i]; break; }
        if (!slot || p->of[i].stamp < slot->stamp) slot = &p->of[i];
    }
    if (slot->ino) of_close_slot(p, slot); /* least recently used */
    slot->ino = ino;
    slot->ni = ni;
    slot->na = na;
    slot->stamp = ++p->clock;
    slot->unsynced = 0;
    f->cached = slot;
    return 0;
}

static int data_close(ntfs_priv *p, dfile *f) {
    if (f->cached || !f->ni) return 0;
    ntfs_attr_close(f->na);
    return ino_put(p, f->ni);
}

static int ntfs_be_read(cmfs_volume *v, cmfs_ino ino, uint64_t offset, void *buf, size_t len, size_t *done) {
    ntfs_priv *p = P(v);
    dfile f;
    int rc = data_open(p, ino, 0, &f);
    if (rc) return rc;
    s64 size = f.na->data_size;
    if ((s64)offset >= size || len == 0) { *done = 0; return data_close(p, &f); }
    if ((uint64_t)size - offset < len) len = (size_t)((uint64_t)size - offset);
    size_t total = 0;
    while (total < len) {
        errno = 0;
        s64 n = ntfs_attr_pread(f.na, (s64)(offset + total), (s64)(len - total), (u8 *)buf + total);
        if (n <= 0) { rc = n < 0 ? neg_errno(EIO) : -EIO; break; }
        total += (size_t)n;
    }
    *done = total;
    int crc = data_close(p, &f);
    return rc ? rc : crc;
}

static int ntfs_be_write(cmfs_volume *v, cmfs_ino ino, uint64_t offset, const void *buf, size_t len, size_t *done) {
    ntfs_priv *p = P(v);
    *done = 0;
    if (offset > (uint64_t)INT64_MAX || len > (uint64_t)INT64_MAX - offset) return -EFBIG;
    if (!p->rw) return -EROFS;
    dfile f;
    int rc = data_open(p, ino, 1, &f);
    if (rc) return rc;
    if (f.na->data_flags & ATTR_COMPRESSION_MASK) { data_close(p, &f); return -EOPNOTSUPP; }
    rc = begin_write(p);
    if (rc) { data_close(p, &f); return rc; }
    size_t total = 0;
    while (total < len) {
        errno = 0;
        s64 n = ntfs_attr_pwrite(f.na, (s64)(offset + total), (s64)(len - total), (const u8 *)buf + total);
        if (n <= 0) { rc = n < 0 ? neg_errno(EIO) : -EIO; break; }
        total += (size_t)n;
    }
    *done = total;
    if (total) {
        ntfs_inode_update_times(f.ni, NTFS_UPDATE_MCTIME);
        set_archive(f.ni);
    }
    if (f.cached) {
        f.cached->unsynced += total;
        if (f.cached->unsynced >= OF_SYNC_BYTES) {
            if (ntfs_inode_sync(f.ni) && !rc) rc = neg_errno(EIO);
            f.cached->unsynced = 0;
        }
    }
    int crc = data_close(p, &f);
    return rc ? rc : crc;
}

static int ntfs_be_truncate(cmfs_volume *v, cmfs_ino ino, uint64_t size) {
    ntfs_priv *p = P(v);
    if (size > (uint64_t)INT64_MAX) return -EFBIG;
    if (!p->rw) return -EROFS;
    dfile f;
    int rc = data_open(p, ino, 1, &f);
    if (rc) return rc;
    if (f.na->data_flags & ATTR_COMPRESSION_MASK) { data_close(p, &f); return -EOPNOTSUPP; }
    rc = begin_write(p);
    if (rc) { data_close(p, &f); return rc; }
    if ((s64)size != f.na->data_size) {
        errno = 0;
        if (ntfs_attr_truncate(f.na, (s64)size)) rc = neg_errno(EIO);
        else set_archive(f.ni);
    }
    if (!rc) ntfs_inode_update_times(f.ni, NTFS_UPDATE_MCTIME);
    int crc = data_close(p, &f);
    return rc ? rc : crc;
}

/* ---- setattr ------------------------------------------------------------------------ */

static int ntfs_be_setattr(cmfs_volume *v, cmfs_ino ino, uint32_t mask, const cmfs_attr *in, cmfs_attr *out) {
    ntfs_priv *p = P(v);
    if ((mask & CMFS_SET_FLAGS) && (in->flags & (CMFS_FLAG_IMMUTABLE | CMFS_FLAG_APPEND))) return -EOPNOTSUPP;
    int changes = mask & (CMFS_SET_MODE | CMFS_SET_ATIME | CMFS_SET_MTIME | CMFS_SET_CTIME | CMFS_SET_BTIME |
                          CMFS_SET_FLAGS);
    ntfs_inode *ni;
    int rc = ino_get(p, ino, &ni);
    if (rc) return rc;
    if (changes) {
        rc = begin_write(p);
        if (rc) { ino_put(p, ni); return rc; }
    }
    uint32_t type = ni_type(ni);
    le32 old = ni->flags;
    if ((mask & CMFS_SET_MODE) && type != CMFS_T_DIR && type != CMFS_T_SYMLINK) {
        if (in->mode & 0200) ni->flags &= ~FILE_ATTR_READONLY;
        else ni->flags |= FILE_ATTR_READONLY;
    }
    if (mask & CMFS_SET_FLAGS) {
        if (in->flags & CMFS_FLAG_HIDDEN) ni->flags |= FILE_ATTR_HIDDEN;
        else ni->flags &= ~FILE_ATTR_HIDDEN;
        if (type != CMFS_T_DIR) {
            if (in->flags & CMFS_FLAG_READONLY) ni->flags |= FILE_ATTR_READONLY;
            else if (!(mask & CMFS_SET_MODE)) ni->flags &= ~FILE_ATTR_READONLY;
        }
    }
    int dirty = ni->flags != old;
    if (mask & CMFS_SET_ATIME) { ni->last_access_time = ts2nt(in->atime); dirty = 1; }
    if (mask & CMFS_SET_MTIME) { ni->last_data_change_time = ts2nt(in->mtime); dirty = 1; }
    if (mask & CMFS_SET_BTIME) { ni->creation_time = ts2nt(in->btime); dirty = 1; }
    if (mask & CMFS_SET_CTIME) { ni->last_mft_change_time = ts2nt(in->ctime); dirty = 1; }
    else if (dirty) ni->last_mft_change_time = ntfs_current_time();
    if (dirty) {
        NInoSetDirty(ni);
        NInoFileNameSetDirty(ni);
    }
    /* uid and gid are ignored on NTFS. */
    return attr_and_put(p, ni, out);
}

/* ---- extended attributes as named data streams --------------------------------------- */

static int stream_name(const char *name, uint16_t **u, int *ulen) {
    size_t n = strlen(name);
    if (n == 0) return -EINVAL;
    int rc = cmfs_ntfs_name_encode(name, n, NM_SFM, u, ulen);
    return rc == -ENAMETOOLONG ? -ENAMETOOLONG : rc ? -EINVAL : 0;
}

static int ntfs_be_getxattr(cmfs_volume *v, cmfs_ino ino, const char *name, void *buf, size_t size, size_t *len) {
    ntfs_priv *p = P(v);
    uint16_t *u;
    int ulen;
    int rc = stream_name(name, &u, &ulen);
    if (rc) return rc == -EINVAL ? -ENOATTR : rc;
    ntfs_inode *ni;
    rc = ino_get(p, ino, &ni);
    if (rc) { free(u); return rc; }
    errno = 0;
    ntfs_attr *na = ntfs_attr_open(ni, AT_DATA, (ntfschar *)u, (u32)ulen);
    if (!na) {
        rc = errno == ENOENT ? -ENOATTR : neg_errno(EIO);
    } else {
        s64 sz = na->data_size;
        if (!buf) {
            *len = (size_t)sz;
        } else if ((uint64_t)sz > size) {
            rc = -ERANGE;
        } else {
            s64 got = 0;
            while (got < sz) {
                s64 n = ntfs_attr_pread(na, got, sz - got, (u8 *)buf + got);
                if (n <= 0) { rc = n < 0 ? neg_errno(EIO) : -EIO; break; }
                got += n;
            }
            *len = (size_t)got;
        }
        ntfs_attr_close(na);
    }
    int crc = ino_put(p, ni);
    free(u);
    return rc ? rc : crc;
}

static int ntfs_be_setxattr(cmfs_volume *v, cmfs_ino ino, const char *name, const void *value, size_t size, int flags) {
    ntfs_priv *p = P(v);
    uint16_t *u;
    int ulen;
    int rc = stream_name(name, &u, &ulen);
    if (rc) return rc;
    if (size > (size_t)INT64_MAX) { free(u); return -E2BIG; }
    ntfs_inode *ni;
    rc = ino_get(p, ino, &ni);
    if (rc) { free(u); return rc; }
    int exists = ntfs_attr_exist(ni, AT_DATA, (ntfschar *)u, (u32)ulen);
    ino_put(p, ni);
    if (exists && (flags & CMFS_XATTR_CREATE)) { free(u); return -EEXIST; }
    if (!exists && (flags & CMFS_XATTR_REPLACE)) { free(u); return -ENOATTR; }
    rc = begin_write(p);
    if (!rc) rc = of_evict(p, ino); /* adding a stream can move the unnamed $DATA record */
    if (rc) { free(u); return rc; }
    rc = ino_get(p, ino, &ni);
    if (rc) { free(u); return rc; }
    ntfs_attr *na = ntfs_attr_open(ni, AT_DATA, (ntfschar *)u, (u32)ulen);
    if (na && (flags & CMFS_XATTR_CREATE)) { rc = -EEXIST; goto out; }
    if (!na) {
        if (errno != ENOENT) { rc = neg_errno(EIO); goto out; }
        if (flags & CMFS_XATTR_REPLACE) { rc = -ENOATTR; goto out; }
        errno = 0;
        if (ntfs_attr_add(ni, AT_DATA, (ntfschar *)u, (u8)ulen, NULL, 0)) { rc = neg_errno(EIO); goto out; }
        na = ntfs_attr_open(ni, AT_DATA, (ntfschar *)u, (u32)ulen);
        if (!na) { rc = neg_errno(EIO); goto out; }
    } else if (na->data_size != 0) {
        errno = 0;
        if (ntfs_attr_truncate(na, 0)) { rc = neg_errno(EIO); goto out; }
    }
    s64 total = 0;
    while ((size_t)total < size) {
        errno = 0;
        s64 n = ntfs_attr_pwrite(na, total, (s64)size - total, (const u8 *)value + total);
        if (n <= 0) { rc = n < 0 ? neg_errno(EIO) : -EIO; break; }
        total += n;
    }
    if (!rc && (na->data_flags & ATTR_COMPRESSION_MASK) && ntfs_attr_pclose(na)) rc = neg_errno(EIO);
    if (!rc) {
        ntfs_inode_update_times(ni, NTFS_UPDATE_CTIME);
        set_archive(ni);
    }
out:
    if (na) ntfs_attr_close(na);
    int crc = ino_put(p, ni);
    free(u);
    return rc ? rc : crc;
}

static int ntfs_be_listxattr(cmfs_volume *v, cmfs_ino ino, char *buf, size_t size, size_t *len) {
    ntfs_priv *p = P(v);
    ntfs_inode *ni;
    int rc = ino_get(p, ino, &ni);
    if (rc) return rc;
    ntfs_attr_search_ctx *ctx = ntfs_attr_get_search_ctx(ni, NULL);
    if (!ctx) { ino_put(p, ni); return -ENOMEM; }
    size_t used = 0;
    while (!ntfs_attr_lookup(AT_DATA, NULL, 0, CASE_SENSITIVE, 0, NULL, 0, ctx)) {
        ATTR_RECORD *a = ctx->attr;
        if (!a->name_length) continue;
        /* An attribute split over extents appears once per extent: list the first only. */
        if (a->non_resident && sle64_to_cpu(a->lowest_vcn) != 0) continue;
        char nm[NAME_BUF];
        size_t nl = 0;
        if (cmfs_ntfs_name_decode((const uint16_t *)((u8 *)a + le16_to_cpu(a->name_offset)), a->name_length, NM_SFM,
                                  nm, sizeof nm, &nl))
            continue;
        if (buf) {
            if (used + nl + 1 > size) { rc = -ERANGE; break; }
            memcpy(buf + used, nm, nl + 1);
        }
        used += nl + 1;
    }
    ntfs_attr_put_search_ctx(ctx);
    int crc = ino_put(p, ni);
    if (!rc) *len = used;
    return rc ? rc : crc;
}

static int ntfs_be_removexattr(cmfs_volume *v, cmfs_ino ino, const char *name) {
    ntfs_priv *p = P(v);
    uint16_t *u;
    int ulen;
    int rc = stream_name(name, &u, &ulen);
    if (rc) return rc == -EINVAL ? -ENOATTR : rc;
    ntfs_inode *ni;
    rc = ino_get(p, ino, &ni);
    if (rc) { free(u); return rc; }
    int exists = ntfs_attr_exist(ni, AT_DATA, (ntfschar *)u, (u32)ulen);
    ino_put(p, ni);
    if (!exists) { free(u); return -ENOATTR; }
    rc = begin_write(p);
    if (!rc) rc = of_evict(p, ino);
    if (!rc) rc = ino_get(p, ino, &ni);
    if (rc) { free(u); return rc; }
    {
        errno = 0;
        if (ntfs_attr_remove(ni, AT_DATA, (ntfschar *)u, (u32)ulen)) rc = neg_errno(EIO);
        else {
            ntfs_inode_update_times(ni, NTFS_UPDATE_CTIME);
            set_archive(ni);
        }
    }
    int crc = ino_put(p, ni);
    free(u);
    return rc ? rc : crc;
}

/* ---- close / forget / sync / statfs / label ----------------------------------------- */

static int ntfs_be_close(cmfs_volume *v, cmfs_ino ino) { return of_evict(P(v), ino); }
static int ntfs_be_forget(cmfs_volume *v, cmfs_ino ino) { return of_evict(P(v), ino); }

static int sync_system_inodes(ntfs_volume *vol) {
    ntfs_inode *sys[] = { vol->mft_ni, vol->mftmirr_ni, vol->lcnbmp_ni, vol->vol_ni, vol->secure_ni };
    int rc = 0;
    for (size_t i = 0; i < sizeof sys / sizeof sys[0]; i++) {
        ntfs_inode *ni = sys[i];
        if (ni && (NInoDirty(ni) || NInoAttrListDirty(ni)) && ntfs_inode_sync(ni) && !rc) rc = neg_errno(EIO);
    }
    return rc;
}

static int ntfs_be_sync(cmfs_volume *v) {
    ntfs_priv *p = P(v);
    if (!p->rw) return 0;
    int rc = of_sync_all(p);
    int r2 = sync_system_inodes(p->vol);
    return rc ? rc : r2;
}

static int ntfs_be_statfs(cmfs_volume *v, cmfs_statfs *out) {
    ntfs_volume *vol = P(v)->vol;
    memset(out, 0, sizeof *out);
    out->block_size = vol->cluster_size;
    out->total_blocks = (uint64_t)vol->nr_clusters;
    s64 fc = vol->free_clusters < 0 ? 0 : vol->free_clusters;
    out->free_blocks = (uint64_t)fc;
    out->avail_blocks = (uint64_t)fc;
    /* Files: MFT records now, plus what the free space could still hold (as ntfs-3g does). */
    int delta = (int)vol->cluster_size_bits - (int)vol->mft_record_size_bits;
    s64 more = delta >= 0 ? fc << delta : fc >> -delta;
    out->total_files = (uint64_t)((vol->mftbmp_na->allocated_size << 3) + more);
    s64 ff = more + (vol->free_mft_records > 0 ? vol->free_mft_records : 0);
    out->free_files = (uint64_t)(ff < 0 ? 0 : ff);
    out->max_name_len = 765;
    out->max_file_size = (uint64_t)0xffffffffu * vol->cluster_size; /* 2^32 - 1 clusters */
    return 0;
}

static int ntfs_be_label(cmfs_volume *v, char *buf, size_t size) {
    ntfs_volume *vol = P(v)->vol;
    const char *l = vol->vol_name ? vol->vol_name : "";
    if (size == 0) return -ERANGE;
    size_t n = strlen(l);
    if (n >= size) {
        n = size - 1;
        while (n > 0 && ((unsigned char)l[n] & 0xc0) == 0x80) n--; /* whole characters only */
    }
    memcpy(buf, l, n);
    buf[n] = 0;
    return 0;
}

/* ---------------------------------------------------------------------------------------
 * Probe (boot sector only)
 * ------------------------------------------------------------------------------------- */

typedef struct bootinfo {
    u32 bps;          /* bytes per sector */
    u32 cluster;      /* bytes per cluster */
    u32 mft_rec;      /* bytes per MFT record */
    u64 sectors;      /* number_of_sectors */
    u64 mft_lcn;
    u64 serial;
} bootinfo;

static int read_boot(const cmfs_device *dev, u8 *sec, bootinfo *bi) {
    if (dev->size_bytes < 512) return -EINVAL;
    if (cmfs_dev_pread(dev, 0, sec, 512)) return -EIO;
    NTFS_BOOT_SECTOR *bs = (NTFS_BOOT_SECTOR *)sec;
    if (memcmp(&bs->oem_id, "NTFS    ", 8) != 0) return -EINVAL;
    quiet_library();
    if (!ntfs_boot_sector_is_ntfs(bs)) return -EINVAL;
    bi->bps = le16_to_cpu(bs->bpb.bytes_per_sector);
    u8 spc = bs->bpb.sectors_per_cluster;
    u32 spcv = spc > 0x80 ? (1u << (256 - spc)) : spc;
    bi->cluster = bi->bps * spcv;
    s8 c = bs->clusters_per_mft_record;
    bi->mft_rec = c > 0 ? (u32)c * bi->cluster : (1u << -c);
    bi->sectors = (u64)sle64_to_cpu(bs->number_of_sectors);
    bi->mft_lcn = (u64)sle64_to_cpu(bs->mft_lcn);
    bi->serial = le64_to_cpu(bs->volume_serial_number);
    if (!bi->bps || !bi->cluster || bi->mft_rec < 512 || bi->mft_rec > 65536) return -EINVAL;
    return 0;
}

/* Reads the label straight from MFT record 3 ($Volume); the first records of $MFT are
 * always contiguous at mft_lcn. */
static void raw_label(const cmfs_device *dev, const bootinfo *bi, char *label, size_t size) {
    label[0] = 0;
    u64 off = bi->mft_lcn * bi->cluster + 3ull * bi->mft_rec;
    if (off + bi->mft_rec > dev->size_bytes) return;
    u8 *rec = malloc(bi->mft_rec);
    if (!rec) return;
    if (cmfs_dev_pread(dev, off, rec, bi->mft_rec) || ntfs_mst_post_read_fixup((NTFS_RECORD *)rec, bi->mft_rec)) goto out;
    MFT_RECORD *m = (MFT_RECORD *)rec;
    if (!ntfs_is_file_record(m->magic)) goto out;
    u32 used = le32_to_cpu(m->bytes_in_use);
    if (used > bi->mft_rec) used = bi->mft_rec;
    u32 pos = le16_to_cpu(m->attrs_offset);
    while (pos + 24 <= used) {
        ATTR_RECORD *a = (ATTR_RECORD *)(rec + pos);
        if (a->type == AT_END) break;
        u32 alen = le32_to_cpu(a->length);
        if (alen < 16 || pos + alen > used) break;
        if (a->type == AT_VOLUME_NAME && !a->non_resident) {
            u32 vlen = le32_to_cpu(a->value_length);
            u16 voff = le16_to_cpu(a->value_offset);
            if (voff + vlen <= alen && vlen <= 256) {
                char tmp[NAME_BUF];
                size_t n = 0;
                if (!cmfs_ntfs_name_decode((const uint16_t *)((u8 *)a + voff), (int)(vlen / 2), 0, tmp, sizeof tmp, &n)) {
                    if (n >= size) {
                        n = size - 1;
                        while (n > 0 && ((unsigned char)tmp[n] & 0xc0) == 0x80) n--;
                    }
                    memcpy(label, tmp, n);
                    label[n] = 0;
                }
            }
            break;
        }
        pos += alen;
    }
out:
    free(rec);
}

static int ntfs_be_probe(const cmfs_device *dev, cmfs_probe_info *info) {
    u8 sec[512];
    bootinfo bi;
    int rc = read_boot(dev, sec, &bi);
    if (rc) return rc;
    info->format = CMFS_FMT_NTFS;
    snprintf(info->uuid, sizeof info->uuid, "%016llX", (unsigned long long)bi.serial);
    info->size_bytes = bi.sectors * bi.bps;
    info->block_size = bi.cluster;
    raw_label(dev, &bi, info->label, sizeof info->label);
    return 0;
}

/* ---------------------------------------------------------------------------------------
 * Assessment: hibernation, Fast Startup, journal, dirty flag
 * ------------------------------------------------------------------------------------- */

enum { HIB_NONE = 0, HIB_HIBERNATED, HIB_FAST_STARTUP };
enum { LOG_CLEAN = 0, LOG_UNCLEAN, LOG_CACHED };

#define HIBER_HEADER 4096

/* Windows' hibernation file. Same rule as ntfs_volume_check_hiberfile(): a hiberfil.sys
 * shorter than its 4 KiB header, or starting with "hibr"/"HIBR", means a saved session
 * ("HORM", hibernate-once-resume-many, too). Fast Startup is told apart by the Hiberboot bit
 * of the PO_MEMORY_IMAGE header (bit 0 of the byte at 0x464 in current Windows 10/11 images,
 * only trusted when the header's LengthSelf covers it). That offset is build-dependent: when
 * it cannot be trusted the volume is reported as hibernated, which is just as unsafe to
 * write. */
static int hiber_state(ntfs_volume *vol, int *state) {
    *state = HIB_NONE;
    ntfs_inode *root = ntfs_inode_open(vol, FILE_root);
    if (!root) return neg_errno(EIO);
    uint16_t *u;
    int ulen;
    int rc = cmfs_ntfs_name_encode("hiberfil.sys", 12, 0, &u, &ulen);
    if (rc) { ntfs_inode_close(root); return rc; }
    u64 m = lookup_name(vol, root, u, ulen, 0);
    if (m == (u64)-1) m = lookup_name(vol, root, u, ulen, 1);
    free(u);
    ntfs_inode_close(root);
    if (m == (u64)-1) return errno == ENOENT || errno == 0 ? 0 : neg_errno(EIO);
    ntfs_inode *ni = ntfs_inode_open(vol, MREF(m));
    if (!ni) return neg_errno(EIO);
    ntfs_attr *na = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
    if (!na) { rc = neg_errno(EIO); ntfs_inode_close(ni); return rc; }
    u8 *hdr = calloc(1, HIBER_HEADER);
    if (!hdr) { ntfs_attr_close(na); ntfs_inode_close(ni); return -ENOMEM; }
    s64 got = ntfs_attr_pread(na, 0, HIBER_HEADER, hdr);
    if (got < 0) rc = neg_errno(EIO);
    else if (got < HIBER_HEADER) *state = HIB_HIBERNATED;
    else if (!memcmp(hdr, "hibr", 4) || !memcmp(hdr, "HIBR", 4) || !memcmp(hdr, "HORM", 4)) {
        u32 length_self = (u32)hdr[0x0c] | (u32)hdr[0x0d] << 8 | (u32)hdr[0x0e] << 16 | (u32)hdr[0x0f] << 24;
        if (length_self >= 0x468 && length_self <= HIBER_HEADER && (hdr[0x464] & 1)) *state = HIB_FAST_STARTUP;
        else *state = HIB_HIBERNATED;
    }
    free(hdr);
    ntfs_attr_close(na);
    ntfs_inode_close(ni);
    return rc;
}

/* $LogFile, the way ntfs-3g's ntfs_volume_check_logfile() judges it: not valid or not clean
 * = unclean; a version 2.0 restart page = Windows kept metadata cached (ntfs-3g refuses it
 * whatever the clean bit says). */
static int log_state(ntfs_volume *vol, int *state) {
    *state = LOG_CLEAN;
    ntfs_inode *ni = ntfs_inode_open(vol, FILE_LogFile);
    if (!ni) return neg_errno(EIO);
    ntfs_attr *na = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
    if (!na) { int rc = neg_errno(EIO); ntfs_inode_close(ni); return rc; }
    RESTART_PAGE_HEADER *rp = NULL;
    if (!ntfs_check_logfile(na, &rp)) *state = LOG_UNCLEAN;
    else if (rp && rp->major_ver == const_cpu_to_sle16(2) && rp->minor_ver == const_cpu_to_sle16(0)) *state = LOG_CACHED;
    else if (!ntfs_is_logfile_clean(na, rp)) *state = LOG_UNCLEAN;
    free(rp);
    ntfs_attr_close(na);
    ntfs_inode_close(ni);
    return 0;
}

typedef struct facts {
    int mounted;        /* read-only mount worked */
    int mount_err;
    int boot_ok;
    int dirty;
    int hib;            /* HIB_* */
    int log;            /* LOG_* */
    int hib_err, log_err;
    int version_ok;
    int too_big;        /* the volume claims more sectors than the device has */
    int major, minor;
} facts;

static void gather_facts(const cmfs_device *dev, facts *f, ntfs_volume **keep, devctx **keep_dc) {
    memset(f, 0, sizeof *f);
    u8 sec[512];
    bootinfo bi;
    f->boot_ok = read_boot(dev, sec, &bi) == 0;
    if (f->boot_ok && bi.sectors * bi.bps > dev->size_bytes) f->too_big = 1;
    ntfs_volume *vol;
    devctx *dc;
    int rc = open_ntfs(dev, 1, &vol, &dc);
    if (rc) { f->mount_err = -rc; return; }
    f->mounted = 1;
    f->dirty = (vol->flags & VOLUME_IS_DIRTY) != 0;
    f->major = vol->major_ver;
    f->minor = vol->minor_ver;
    f->version_ok = ntfs_version_is_supported(vol) == 0;
    f->hib_err = hiber_state(vol, &f->hib);
    f->log_err = log_state(vol, &f->log);
    if (f->hib_err) f->hib = HIB_HIBERNATED; /* could not tell: assume the worst */
    if (f->log_err) f->log = LOG_UNCLEAN;
    if (keep) { *keep = vol; *keep_dc = dc; }
    else close_ntfs(vol, dc);
}

static uint32_t facts_issues(const facts *f) {
    uint32_t is = 0;
    if (f->hib == HIB_HIBERNATED) is |= CMFS_ISSUE_HIBERNATED;
    else if (f->hib == HIB_FAST_STARTUP) is |= CMFS_ISSUE_FAST_STARTUP;
    else if (f->log != LOG_CLEAN) is |= CMFS_ISSUE_UNCLEAN_LOGFILE; /* hibernation explains the journal state */
    if (f->dirty) is |= CMFS_ISSUE_DIRTY;
    if (f->mounted && !f->version_ok) is |= CMFS_ISSUE_RO_FEATURES;
    return is;
}

static int ntfs_be_assess(const cmfs_device *dev, cmfs_assessment *out) {
    facts f;
    gather_facts(dev, &f, NULL, NULL);
    if (!f.mounted) {
        out->can_mount = 0;
        out->can_write = 0;
        cmfs_detail(out, "NTFS metadata could not be read (%s), so the volume cannot be mounted.", strerror(f.mount_err));
        return 0;
    }
    out->can_mount = 1;
    out->issues |= facts_issues(&f);
    char why[400] = "";
    if (out->issues & CMFS_ISSUE_HIBERNATED)
        strlcat(why, "Windows is hibernated and its hibernation file holds a saved session", sizeof why);
    else if (out->issues & CMFS_ISSUE_FAST_STARTUP)
        strlcat(why, "Windows was shut down with Fast Startup and still caches this volume's metadata", sizeof why);
    else if (out->issues & CMFS_ISSUE_UNCLEAN_LOGFILE)
        strlcat(why, f.log == LOG_CACHED
                         ? "the NTFS journal says Windows kept this volume's metadata cached (Fast Startup or "
                           "hibernation elsewhere, or the disk was not removed safely)"
                         : "the NTFS journal is not clean (the disk was not removed safely)",
                sizeof why);
    if (out->issues & CMFS_ISSUE_DIRTY) {
        if (why[0]) strlcat(why, ", and ", sizeof why);
        strlcat(why, "the NTFS dirty flag is set, so Windows wants to check the volume", sizeof why);
    }
    if (out->issues & CMFS_ISSUE_RO_FEATURES) {
        char b[96];
        snprintf(b, sizeof b, "NTFS version %d.%d is not supported for writing", f.major, f.minor);
        if (why[0]) strlcat(why, ", and ", sizeof why);
        strlcat(why, b, sizeof why);
    }
    if (f.too_big) {
        if (why[0]) strlcat(why, ", and ", sizeof why);
        strlcat(why, "the volume is larger than the device", sizeof why);
    }
    out->can_write = !out->issues && !f.too_big;
    if (why[0]) {
        why[0] = (char)(why[0] >= 'a' && why[0] <= 'z' ? why[0] - 'a' + 'A' : why[0]);
        cmfs_detail(out, "%s.", why);
    }
    return 0;
}

/* ---------------------------------------------------------------------------------------
 * Mount / unmount
 * ------------------------------------------------------------------------------------- */

static int ntfs_be_mount(cmfs_volume *v, int flags, cmfs_assessment *assessment) {
    (void)assessment;
    int ro = (flags & CMFS_MOUNT_RDONLY) != 0;
    ntfs_volume *vol;
    devctx *dc;
    int rc = open_ntfs(v->dev, ro, &vol, &dc);
    if (rc) return !ro && (rc == -EPERM || rc == -EOPNOTSUPP) ? -EROFS : rc;
    if (!ro && (vol->flags & VOLUME_IS_DIRTY)) { close_ntfs(vol, dc); return -EROFS; }
    errno = 0;
    if (ntfs_volume_get_free_space(vol)) { rc = neg_errno(EIO); close_ntfs(vol, dc); return rc; }
    ntfs_priv *p = calloc(1, sizeof *p);
    if (!p) { close_ntfs(vol, dc); return -ENOMEM; }
    p->vol = vol;
    p->dc = dc;
    p->rw = !ro;
    p->orig_flags = vol->flags;
    v->priv = p;
    v->root = FILE_root;
    v->case_sensitive = 0;
    v->readonly = ro;
    return 0;
}

static int ntfs_be_unmount(cmfs_volume *v) {
    ntfs_priv *p = P(v);
    if (!p) return 0;
    int rc = of_evict_all(p);
    if (p->rw) {
        int r = sync_system_inodes(p->vol);
        if (!rc) rc = r;
        if (p->marked_dirty) {
            r = cmfs_dev_flush(p->dc->dev);
            if (!rc) rc = r;
            /* Only a volume whose every change reached the device is marked clean again. */
            if (!rc && !p->dc->io_error) {
                if (ntfs_volume_write_flags(p->vol, p->orig_flags & ~VOLUME_IS_DIRTY)) rc = neg_errno(EIO);
            }
        }
    }
    errno = 0;
    if (ntfs_umount(p->vol, FALSE) && !rc) rc = neg_errno(EIO);
    free(p->dc);
    free(p);
    v->priv = NULL;
    return rc;
}

/* ---------------------------------------------------------------------------------------
 * Health check (read-only)
 * ------------------------------------------------------------------------------------- */

typedef struct ck {
    cmfs_report_cb report;
    cmfs_progress_cb progress;
    void *ctx;
    cmfs_check_summary *s;
    ntfs_volume *vol;
    u8 *seen;          /* one bit per MFT record */
    u64 nrec;
    u64 visited, total;
    int last_permille;
    int cancelled;
    u32 unreadable;
    /* children of the directory being listed */
    struct ckent { u64 ino; unsigned dt; } *kids;
    size_t nkids, capkids;
    /* directories still to list */
    u64 *stack;
    size_t nstack, capstack;
} ck;

#define CK_MAX_DETAIL 20

static void ck_unreadable(ck *c, const char *what) {
    c->unreadable++;
    if (c->unreadable <= CK_MAX_DETAIL)
        cmfs_report(c->report, c->ctx, c->s, CMFS_SEV_PROBLEM, "tree.unreadable", "%s", what);
    else {
        c->s->problems++;
    }
}

static int ck_tick(ck *c) {
    if (!c->progress) return 0;
    u64 t = c->total ? c->total : 1;
    int pm = (int)(c->visited * 1000 / t);
    if (pm > 999) pm = 999;
    if (pm != c->last_permille) {
        c->last_permille = pm;
        if (c->progress(c->ctx, pm)) { c->cancelled = 1; return 1; }
    }
    return 0;
}

static int ck_filldir(void *dirent, const ntfschar *name, const int name_len, const int name_type,
                      const s64 pos, const MFT_REF mref, const unsigned dt_type) {
    ck *c = dirent;
    (void)name_len;
    if (name_type == FILE_NAME_DOS) return 0;
    if (pos < 2 && name[0] == const_cpu_to_le16('.')) return 0;
    u64 m = MREF(mref);
    if (!ino_reachable(m) || m == FILE_root) return 0;
    if (c->nkids == c->capkids) {
        size_t nc = c->capkids ? c->capkids * 2 : 256;
        void *nk = realloc(c->kids, nc * sizeof *c->kids);
        if (!nk) return -1;
        c->kids = nk;
        c->capkids = nc;
    }
    c->kids[c->nkids].ino = m;
    c->kids[c->nkids].dt = dt_type;
    c->nkids++;
    return 0;
}

static int ck_push(ck *c, u64 ino) {
    if (c->nstack == c->capstack) {
        size_t nc = c->capstack ? c->capstack * 2 : 256;
        void *ns = realloc(c->stack, nc * sizeof *c->stack);
        if (!ns) return -ENOMEM;
        c->stack = ns;
        c->capstack = nc;
    }
    c->stack[c->nstack++] = ino;
    return 0;
}

static int ck_mark(ck *c, u64 ino) {
    if (ino >= c->nrec) return 0;
    if (c->seen[ino >> 3] & (1u << (ino & 7))) return 1;
    c->seen[ino >> 3] |= (u8)(1u << (ino & 7));
    return 0;
}

static void ck_item(ck *c, u64 ino) {
    if (ck_mark(c, ino)) return; /* another name of an inode already counted */
    c->visited++;
    ntfs_inode *ni = ntfs_inode_open(c->vol, (MFT_REF)ino);
    if (!ni) { ck_unreadable(c, "An item's file record could not be read."); return; }
    uint32_t type = ni_type(ni);
    if (type == CMFS_T_DIR) {
        c->s->directories++;
        if (ck_push(c, ino)) c->cancelled = 1;
    } else if (type == CMFS_T_SYMLINK) {
        c->s->symlinks++;
        if (ni->flags & FILE_ATTR_REPARSE_POINT) {
            s64 sz = 0;
            void *r = ntfs_attr_readall(ni, AT_REPARSE_POINT, NULL, 0, &sz);
            if (!r) ck_unreadable(c, "A link's reparse data could not be read.");
            free(r);
        }
    } else {
        c->s->files++;
        c->s->bytes_in_files += (uint64_t)ni->data_size;
        if (!(ni->flags & (FILE_ATTR_REPARSE_POINT | FILE_ATTR_ENCRYPTED))) {
            ntfs_attr *na = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
            if (!na) {
                if (errno != ENOENT) ck_unreadable(c, "A file's data attribute could not be opened.");
            } else {
                if (NAttrNonResident(na) && ntfs_attr_map_whole_runlist(na))
                    ck_unreadable(c, "A file's cluster map could not be read.");
                ntfs_attr_close(na);
            }
        }
    }
    ntfs_inode_close(ni);
}

static void ck_walk(ck *c) {
    ck_mark(c, FILE_root);
    c->visited++;
    c->s->directories++;
    if (ck_push(c, FILE_root)) return;
    while (c->nstack && !c->cancelled) {
        u64 dir = c->stack[--c->nstack];
        ntfs_inode *dn = ntfs_inode_open(c->vol, (MFT_REF)dir);
        if (!dn) { ck_unreadable(c, "A directory's file record could not be read."); continue; }
        c->nkids = 0;
        s64 pos = 0;
        errno = 0;
        if (ntfs_readdir(dn, &pos, c, ck_filldir)) ck_unreadable(c, "A directory index could not be read completely.");
        ntfs_inode_close(dn);
        for (size_t i = 0; i < c->nkids && !c->cancelled; i++) {
            ck_item(c, c->kids[i].ino);
            if (ck_tick(c)) break;
        }
    }
}

static int ntfs_be_check(const cmfs_device *dev, int quick, cmfs_report_cb report, cmfs_progress_cb progress,
                         void *ctx, cmfs_check_summary *s) {
    if (progress && progress(ctx, 0)) { s->complete = 0; return 0; }
    u8 sec[512], bak[512];
    bootinfo bi;
    int rc = read_boot(dev, sec, &bi);
    if (rc) {
        cmfs_report(report, ctx, s, CMFS_SEV_PROBLEM, "ntfs.boot-sector", "The NTFS boot sector is not valid.");
        s->complete = 1;
        return 0;
    }
    cmfs_report(report, ctx, s, CMFS_SEV_INFO, "ntfs.boot-sector",
                "The NTFS boot sector is valid (%u-byte sectors, %u-byte clusters).", bi.bps, bi.cluster);
    u64 vol_bytes = bi.sectors * bi.bps;
    if (vol_bytes > dev->size_bytes) {
        cmfs_report(report, ctx, s, CMFS_SEV_PROBLEM, "ntfs.size",
                    "The volume is larger than the device it is on, so its end is missing.");
    } else if (vol_bytes + bi.bps <= dev->size_bytes) {
        if (cmfs_dev_pread(dev, vol_bytes, bak, 512) == 0 && memcmp(sec, bak, 512) != 0)
            cmfs_report(report, ctx, s, CMFS_SEV_WARNING, "ntfs.boot-backup",
                        "The backup boot sector does not match the boot sector.");
    }

    ntfs_volume *vol = NULL;
    devctx *dc = NULL;
    facts f;
    gather_facts(dev, &f, quick ? NULL : &vol, &dc);
    if (!f.mounted) {
        cmfs_report(report, ctx, s, CMFS_SEV_PROBLEM, "ntfs.metadata",
                    "The NTFS metadata could not be read (%s).", strerror(f.mount_err));
        s->complete = 1;
        return 0;
    }
    uint32_t is = facts_issues(&f);
    if (is & CMFS_ISSUE_HIBERNATED)
        cmfs_report(report, ctx, s, CMFS_SEV_WARNING, "ntfs.hibernated",
                    "Windows is hibernated on this volume; resume and shut down Windows before writing to it.");
    if (is & CMFS_ISSUE_FAST_STARTUP)
        cmfs_report(report, ctx, s, CMFS_SEV_WARNING, "ntfs.fast-startup",
                    "Windows was shut down with Fast Startup and still caches this volume's metadata.");
    if (is & CMFS_ISSUE_UNCLEAN_LOGFILE)
        cmfs_report(report, ctx, s, CMFS_SEV_WARNING, "ntfs.unclean-log",
                    f.log == LOG_CACHED ? "The NTFS journal says Windows kept this volume's metadata cached."
                                        : "The NTFS journal was not closed cleanly, so the disk was not removed safely.");
    if (is & CMFS_ISSUE_DIRTY)
        cmfs_report(report, ctx, s, CMFS_SEV_WARNING, "ntfs.dirty",
                    "The NTFS dirty flag is set, so Windows will check this volume the next time it uses it.");
    if (is & CMFS_ISSUE_RO_FEATURES)
        cmfs_report(report, ctx, s, CMFS_SEV_WARNING, "ntfs.version",
                    "NTFS version %d.%d can be read but not written.", f.major, f.minor);
    if (!is)
        cmfs_report(report, ctx, s, CMFS_SEV_INFO, "ntfs.state",
                    "The volume was closed cleanly and is not in use by Windows.");
    if (quick) {
        if (progress) progress(ctx, 1000);
        s->complete = 1;
        return 0;
    }

    /* Full check: walk the whole tree on the read-only mount gather_facts kept open. */
    ck c;
    memset(&c, 0, sizeof c);
    c.report = report;
    c.progress = progress;
    c.ctx = ctx;
    c.s = s;
    c.vol = vol;
    c.last_permille = -1;
    c.nrec = (u64)(vol->mft_na->data_size >> vol->mft_record_size_bits);
    c.seen = calloc(1, (size_t)(c.nrec / 8 + 1));
    rc = 0;
    if (!c.seen) rc = -ENOMEM;
    else {
        s64 free_recs = ntfs_attr_get_free_bits(vol->mftbmp_na);
        u64 bits = (u64)vol->mftbmp_na->data_size * 8;
        if (bits > c.nrec) bits = c.nrec;
        c.total = free_recs >= 0 && (u64)free_recs < bits ? bits - (u64)free_recs : c.nrec;
        ck_walk(&c);
        if (c.unreadable > CK_MAX_DETAIL)
            cmfs_report(report, ctx, NULL, CMFS_SEV_PROBLEM, "tree.unreadable",
                        "%u more items could not be read.", c.unreadable - CK_MAX_DETAIL);
        if (!c.cancelled) {
            s64 fc = ntfs_attr_get_free_bits(vol->lcnbmp_na);
            if (fc < 0)
                cmfs_report(report, ctx, s, CMFS_SEV_PROBLEM, "ntfs.bitmap", "The cluster bitmap could not be read.");
            else if (fc > vol->nr_clusters)
                cmfs_report(report, ctx, s, CMFS_SEV_PROBLEM, "ntfs.bitmap",
                            "The cluster bitmap counts more free clusters than the volume has.");
            else if ((u64)vol->lcnbmp_na->data_size * 8 < (u64)vol->nr_clusters)
                cmfs_report(report, ctx, s, CMFS_SEV_PROBLEM, "ntfs.bitmap",
                            "The cluster bitmap is smaller than the volume.");
            else
                cmfs_report(report, ctx, s, CMFS_SEV_INFO, "ntfs.bitmap",
                            "The cluster bitmap is readable and %lld of %lld clusters are free.",
                            (long long)fc, (long long)vol->nr_clusters);
        }
    }
    free(c.seen);
    free(c.kids);
    free(c.stack);
    close_ntfs(vol, dc);
    if (rc) return rc;
    s->complete = !c.cancelled;
    if (!c.cancelled && progress) progress(ctx, 1000);
    return 0;
}

/* ---------------------------------------------------------------------------------------
 * The backend
 * ------------------------------------------------------------------------------------- */

const cmfs_backend cmfs_ntfs_backend = {
    .name = "ntfs",
    .probe = ntfs_be_probe,
    .assess = ntfs_be_assess,
    .mount = ntfs_be_mount,
    .unmount = ntfs_be_unmount,
    .sync = ntfs_be_sync,
    .label = ntfs_be_label,
    .statfs = ntfs_be_statfs,
    .getattr = ntfs_be_getattr,
    .lookup = ntfs_be_lookup,
    .readdir = ntfs_be_readdir,
    .create = ntfs_be_create,
    .mkdir = ntfs_be_mkdir,
    .symlink = ntfs_be_symlink,
    .link = ntfs_be_link,
    .unlink = ntfs_be_unlink,
    .rmdir = ntfs_be_rmdir,
    .rename = ntfs_be_rename,
    .readlink = ntfs_be_readlink,
    .read = ntfs_be_read,
    .write = ntfs_be_write,
    .truncate = ntfs_be_truncate,
    .setattr = ntfs_be_setattr,
    .getxattr = ntfs_be_getxattr,
    .setxattr = ntfs_be_setxattr,
    .listxattr = ntfs_be_listxattr,
    .removexattr = ntfs_be_removexattr,
    .close = ntfs_be_close,
    .forget = ntfs_be_forget,
    .check = ntfs_be_check,
};
