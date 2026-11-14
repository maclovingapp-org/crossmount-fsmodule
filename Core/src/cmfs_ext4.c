/*
 * cmfs_ext4.c - the ext2/ext3/ext4 backend of the Crossmount FS core, on lwext4.
 *
 * Copyright (c) 2026 Macloving. GPL-2.0-or-later, see FSModule/LICENSE.
 *
 * Design notes
 *   - Every volume has its own lwext4 mount point and block device (ext4_cm.h); lwext4's
 *     global device and mount tables are never used, so volumes need no global lock.
 *   - Metadata goes through lwext4's write-back block cache. File data never does: it is
 *     read and written straight to the device, and the cache is invalidated for every
 *     data block before it is written, so a stale cached copy can never be flushed over
 *     file data.
 *   - Crash safety: a read-write mount clears EXT2_VALID_FS in the superblock and flushes
 *     it before anything else is written; a clean unmount sets it again after every other
 *     block is on the disk. A disk unplugged in between is "not clean", so e2fsck (and
 *     the Linux boot fsck) runs a full check. The journal is never used or replayed.
 *   - Extended attributes are implemented here (in-inode area and one xattr block, with
 *     shared-block copy-on-write), not with lwext4's ext4_xattr.c.
 *   - The library never prints and never logs names, paths or contents.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cmfs_internal.h"

#include <ext4_config.h>
#include <ext4_types.h>
#include <ext4_misc.h>
#include <ext4_errno.h>
#include <ext4_blockdev.h>
#include <ext4_bcache.h>
#include <ext4_fs.h>
#include <ext4_super.h>
#include <ext4_inode.h>
#include <ext4_dir.h>
#include <ext4_dir_idx.h>
#include <ext4_balloc.h>
#include <ext4_block_group.h>
#include <ext4_extent.h>
#include <ext4_crc32.h>
#include <ext4_trans.h>
#include <ext4_bitmap.h>
#include <ext4_cm.h>

#ifndef ENOATTR
#define ENOATTR ENODATA
#endif

/* ---------------------------------------------------------------------------------------
 * On-disk constants (Linux names and values)
 * ------------------------------------------------------------------------------------- */

#define SB_OFFSET 1024
#define SB_MAGIC 0xEF53

#define ST_VALID 0x0001
#define ST_ERROR 0x0002
#define ST_ORPHAN 0x0004

#define C_HAS_JOURNAL 0x0004
#define C_EXCLUDE_BITMAP 0x0100
#define C_SPARSE_SUPER2 0x0200

#define R_SPARSE_SUPER 0x0001
#define R_LARGE_FILE 0x0002
#define R_BTREE_DIR 0x0004
#define R_HUGE_FILE 0x0008
#define R_GDT_CSUM 0x0010
#define R_DIR_NLINK 0x0020
#define R_EXTRA_ISIZE 0x0040
#define R_HAS_SNAPSHOT 0x0080
#define R_QUOTA 0x0100
#define R_BIGALLOC 0x0200
#define R_METADATA_CSUM 0x0400
#define R_REPLICA 0x0800
#define R_READONLY 0x1000
#define R_PROJECT 0x2000
#define R_SHARED_BLOCKS 0x4000
#define R_VERITY 0x8000
#define R_ORPHAN_PRESENT 0x10000

#define I_COMPRESSION 0x0001
#define I_FILETYPE 0x0002
#define I_RECOVER 0x0004
#define I_JOURNAL_DEV 0x0008
#define I_META_BG 0x0010
#define I_EXTENTS 0x0040
#define I_64BIT 0x0080
#define I_MMP 0x0100
#define I_FLEX_BG 0x0200
#define I_EA_INODE 0x0400
#define I_DIRDATA 0x1000
#define I_CSUM_SEED 0x2000
#define I_LARGEDIR 0x4000
#define I_INLINE_DATA 0x8000
#define I_ENCRYPT 0x10000
#define I_CASEFOLD 0x20000

/* Read and written correctly by this backend (verified with e2fsck -fn). */
#define R_WRITABLE (R_SPARSE_SUPER | R_LARGE_FILE | R_BTREE_DIR | R_HUGE_FILE | R_GDT_CSUM | \
                    R_DIR_NLINK | R_EXTRA_ISIZE | R_METADATA_CSUM)
#define I_WRITABLE (I_FILETYPE | I_META_BG | I_EXTENTS | I_64BIT | I_FLEX_BG | I_CSUM_SEED)
/* Readable, but writing would leave them inconsistent. RECOVER is reported on its own. */
#define I_READABLE (I_WRITABLE | I_RECOVER | I_MMP | I_EA_INODE | I_LARGEDIR | I_ENCRYPT | I_CASEFOLD)
#define C_NOT_WRITABLE (C_SPARSE_SUPER2 | C_EXCLUDE_BITMAP)

/* Inode flags */
#define IF_SECRM 0x00000001
#define IF_IMMUTABLE 0x00000010
#define IF_APPEND 0x00000020
#define IF_NODUMP 0x00000040
#define IF_ENCRYPT 0x00000800
#define IF_INDEX 0x00001000
#define IF_HUGE_FILE 0x00040000
#define IF_EXTENTS 0x00080000
#define IF_VERITY 0x00100000
#define IF_EA_INODE 0x00200000
#define IF_INLINE_DATA 0x10000000
#define IF_CASEFOLD 0x40000000

#define S_IFMT_ 0170000
#define S_IFDIR_ 0040000
#define S_IFREG_ 0100000
#define S_IFLNK_ 0120000
#define S_ISGID_ 0002000

/* Extended attributes */
#define XA_MAGIC 0xEA020000u
#define XA_INDEX_USER 1
#define XA_ROUND 3u
#define XA_ENTRY_SIZE 16u
#define XA_LEN(nlen) (((nlen) + XA_ROUND + XA_ENTRY_SIZE) & ~XA_ROUND)
#define XA_VSIZE(size) (((size) + XA_ROUND) & ~XA_ROUND)
#define XA_BLOCK_HDR 32u
#define XA_MAX_VALUE 65536u

#define CACHE_BYTES (16u << 20)
#define MAX_LINKS 65000u

/* ---------------------------------------------------------------------------------------
 * Volume state
 * ------------------------------------------------------------------------------------- */

typedef struct ext_vol {
    const cmfs_device *dev;
    struct ext4_blockdev bd;
    struct ext4_blockdev_iface iface;
    uint8_t *ph_buf;
    struct ext4_mountpoint *mp;
    struct ext4_fs *fs;
    int ro;
    int mounted;
    int io_failed;      /* a device write failed: never mark clean */
    int uncertain;      /* an operation failed half way: never mark clean */
    uint32_t bs;
    uint32_t inode_size;
    uint8_t *zero;      /* one zeroed block */
    time_t last_flush;  /* CLOCK_MONOTONIC seconds of the last metadata flush */
} ext_vol;

static inline uint16_t le16(const void *p) { const uint8_t *b = p; return (uint16_t)(b[0] | b[1] << 8); }
static inline uint32_t le32(const void *p) {
    const uint8_t *b = p;
    return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}
static inline void put16(void *p, uint16_t v) { uint8_t *b = p; b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); }
static inline void put32(void *p, uint32_t v) {
    uint8_t *b = p;
    b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); b[2] = (uint8_t)(v >> 16); b[3] = (uint8_t)(v >> 24);
}

/* lwext4 returns positive errno values (and one private negative code). */
static int lw(int r) {
    if (r == EOK) return 0;
    if (r < 0) return -EIO;
    return -r;
}

/* Errors that leave the volume exactly as it was before the call. */
static int expected_error(int rc) {
    switch (rc) {
    case 0: case -ENOENT: case -EEXIST: case -ENOTEMPTY: case -EINVAL: case -EPERM:
    case -ENAMETOOLONG: case -ENOTDIR: case -EISDIR: case -EROFS: case -EFBIG:
    case -E2BIG: case -ENOATTR: case -ERANGE: case -EMLINK: case -EACCES: case -ENOTSUP:
        return 1;
    default:
        return 0;
    }
}

static int note(ext_vol *v, int rc) {
    if (!expected_error(rc) && rc != -ENOSPC) v->uncertain = 1;
    return rc;
}

/* ---------------------------------------------------------------------------------------
 * Superblock facts (probe, assess, check) - read-only, without lwext4
 * ------------------------------------------------------------------------------------- */

static int read_sb(const cmfs_device *dev, struct ext4_sblock *sb) {
    if (dev->size_bytes < SB_OFFSET + sizeof *sb) return -EINVAL;
    if (cmfs_dev_pread(dev, SB_OFFSET, sb, sizeof *sb)) return -EIO;
    if (to_le16(sb->magic) != SB_MAGIC) return -EINVAL;
    return 0;
}

static uint64_t sb_blocks(const struct ext4_sblock *sb) {
    uint64_t v = to_le32(sb->blocks_count_lo);
    if (to_le32(sb->features_incompatible) & I_64BIT) v |= (uint64_t)to_le32(sb->blocks_count_hi) << 32;
    return v;
}

static uint64_t sb_r_blocks(const struct ext4_sblock *sb) {
    uint64_t v = to_le32(sb->reserved_blocks_count_lo);
    if (to_le32(sb->features_incompatible) & I_64BIT) v |= (uint64_t)to_le32(sb->reserved_blocks_count_hi) << 32;
    return v;
}

/* Structural sanity of the superblock. NULL if sane, else a short reason. */
static const char *sb_insane(const struct ext4_sblock *sb) {
    uint32_t logbs = to_le32(sb->log_block_size);
    if (logbs > 6) return "block size out of range";
    uint32_t bs = 1024u << logbs;
    if (to_le32(sb->rev_level) > 1) return "unknown revision level";
    uint32_t bpg = to_le32(sb->blocks_per_group), ipg = to_le32(sb->inodes_per_group);
    if (!bpg || bpg > 8 * bs) return "bad blocks per group";
    if (!ipg || ipg > 8 * bs) return "bad inodes per group";
    uint64_t blocks = sb_blocks(sb);
    uint32_t first = to_le32(sb->first_data_block);
    if (blocks <= first) return "bad block count";
    if (bs == 1024 ? first > 1 : first != 0) return "bad first data block";
    uint32_t isz = to_le32(sb->rev_level) == 0 ? 128 : to_le16(sb->inode_size);
    if (isz < 128 || isz > bs || (isz & (isz - 1))) return "bad inode size";
    if (to_le32(sb->rev_level) > 0 && to_le32(sb->first_inode) < 11) return "bad first inode";
    uint64_t groups = (blocks - first + bpg - 1) / bpg;
    if ((uint64_t)ipg * groups < to_le32(sb->inodes_count) || to_le32(sb->inodes_count) == 0)
        return "inode count does not match the groups";
    if (to_le32(sb->features_incompatible) & I_64BIT) {
        uint16_t ds = to_le16(sb->desc_size);
        if (ds < 64 || ds > 1024 || (ds & (ds - 1))) return "bad group descriptor size";
    }
    return NULL;
}

static cmfs_format sb_format(const struct ext4_sblock *sb) {
    uint32_t in = to_le32(sb->features_incompatible), ro = to_le32(sb->features_read_only);
    uint32_t c = to_le32(sb->features_compatible);
    /* blkid's rule: anything beyond what ext3 knows makes it ext4. */
    if ((in & ~(uint32_t)(I_FILETYPE | I_RECOVER | I_META_BG)) ||
        (ro & ~(uint32_t)(R_SPARSE_SUPER | R_LARGE_FILE | R_BTREE_DIR)))
        return CMFS_FMT_EXT4;
    if (c & C_HAS_JOURNAL) return CMFS_FMT_EXT3;
    return CMFS_FMT_EXT2;
}

static void feature_names(char *buf, size_t size, uint32_t in, uint32_t ro, uint32_t compat) {
    static const struct { int kind; uint32_t bit; const char *name; } tbl[] = {
        { 0, I_COMPRESSION, "compression" }, { 0, I_JOURNAL_DEV, "journal_dev" },
        { 0, I_MMP, "mmp" }, { 0, I_EA_INODE, "ea_inode" }, { 0, I_DIRDATA, "dirdata" },
        { 0, I_LARGEDIR, "large_dir" }, { 0, I_INLINE_DATA, "inline_data" },
        { 0, I_ENCRYPT, "encrypt" }, { 0, I_CASEFOLD, "casefold" },
        { 1, R_HAS_SNAPSHOT, "snapshot" }, { 1, R_QUOTA, "quota" }, { 1, R_BIGALLOC, "bigalloc" },
        { 1, R_REPLICA, "replica" }, { 1, R_READONLY, "read-only" }, { 1, R_PROJECT, "project" },
        { 1, R_SHARED_BLOCKS, "shared_blocks" }, { 1, R_VERITY, "verity" },
        { 1, R_ORPHAN_PRESENT, "orphan_present" },
        { 2, C_SPARSE_SUPER2, "sparse_super2" }, { 2, C_EXCLUDE_BITMAP, "exclude_bitmap" },
    };
    size_t used = 0;
    buf[0] = 0;
    uint32_t rest[3] = { in, ro, compat };
    for (size_t i = 0; i < sizeof tbl / sizeof tbl[0]; i++) {
        if (!(rest[tbl[i].kind] & tbl[i].bit)) continue;
        rest[tbl[i].kind] &= ~tbl[i].bit;
        used += (size_t)snprintf(buf + used, used < size ? size - used : 0, "%s%s", used ? ", " : "", tbl[i].name);
    }
    static const char *kinds[3] = { "incompat", "ro_compat", "compat" };
    for (int k = 0; k < 3; k++)
        if (rest[k])
            used += (size_t)snprintf(buf + used, used < size ? size - used : 0, "%sunknown %s 0x%x",
                                     used ? ", " : "", kinds[k], rest[k]);
}

typedef struct sb_facts {
    uint32_t issues;
    int can_mount, can_write;
    uint32_t unsupported_in;  /* incompat bits that cannot be read */
    uint32_t ro_in, ro_ro, ro_c; /* bits that make it read-only */
    const char *insane;
    int orphans;
    int small_device;
} sb_facts;

static void sb_classify(const cmfs_device *dev, const struct ext4_sblock *sb, sb_facts *f) {
    memset(f, 0, sizeof *f);
    f->can_mount = 1;
    f->can_write = 1;
    f->insane = sb_insane(sb);
    if (f->insane) {
        f->issues |= CMFS_ISSUE_UNSUPPORTED;
        f->can_mount = f->can_write = 0;
        return;
    }
    uint32_t in = to_le32(sb->features_incompatible), ro = to_le32(sb->features_read_only);
    uint32_t c = to_le32(sb->features_compatible);
    uint16_t state = to_le16(sb->state);
    uint32_t bs = 1024u << to_le32(sb->log_block_size);

    if (to_le32(sb->rev_level) > 0) {
        f->unsupported_in = in & ~(uint32_t)I_READABLE;
        f->ro_in = in & ~(uint32_t)I_WRITABLE & ~(uint32_t)I_RECOVER & ~f->unsupported_in;
        f->ro_ro = ro & ~(uint32_t)R_WRITABLE;
        f->ro_c = c & C_NOT_WRITABLE;
    }
    if (f->unsupported_in) {
        f->issues |= CMFS_ISSUE_UNSUPPORTED;
        f->can_mount = f->can_write = 0;
    }
    if (f->ro_in || f->ro_ro || f->ro_c) {
        f->issues |= CMFS_ISSUE_RO_FEATURES;
        f->can_write = 0;
    }
    if ((in & I_RECOVER) && (c & C_HAS_JOURNAL)) {
        f->issues |= CMFS_ISSUE_JOURNAL_REPLAY;
        f->can_write = 0;
    }
    if (state & ST_ERROR) {
        f->issues |= CMFS_ISSUE_ERRORS;
        f->can_write = 0;
    }
    if (!(state & ST_VALID) || (state & ST_ORPHAN)) {
        f->issues |= CMFS_ISSUE_DIRTY;
        f->can_write = 0;
    }
    if (to_le32(sb->last_orphan) != 0) {
        f->orphans = 1;
        f->issues |= CMFS_ISSUE_DIRTY;
        f->can_write = 0;
    }
    if (sb_blocks(sb) * bs > dev->size_bytes) {
        f->small_device = 1;
        f->issues |= CMFS_ISSUE_UNSUPPORTED;
        f->can_mount = f->can_write = 0;
    }
    /* Advice only. */
    int16_t maxmnt = (int16_t)to_le16(sb->max_mount_count);
    uint32_t interval = to_le32(sb->check_interval);
    time_t now = time(NULL);
    if ((maxmnt > 0 && to_le16(sb->mount_count) >= (uint16_t)maxmnt) ||
        (interval && (uint64_t)now >= (uint64_t)to_le32(sb->last_check_time) + interval))
        f->issues |= CMFS_ISSUE_NEEDS_CHECK;
}

static void facts_detail(const struct ext4_sblock *sb, const sb_facts *f, cmfs_assessment *a) {
    char feats[256];
    const char *fmt = cmfs_format_name(sb_format(sb));
    if (f->insane) { cmfs_detail(a, "%s superblock is not usable (%s).", fmt, f->insane); return; }
    if (f->small_device) { cmfs_detail(a, "%s file system is larger than the device.", fmt); return; }
    if (f->unsupported_in) {
        feature_names(feats, sizeof feats, f->unsupported_in, 0, 0);
        cmfs_detail(a, "%s uses features Crossmount cannot read (%s).", fmt, feats);
        return;
    }
    char why[400];
    size_t u = 0;
    why[0] = 0;
#define ADD(...) u += (size_t)snprintf(why + u, u < sizeof why ? sizeof why - u : 0, __VA_ARGS__)
    if (f->issues & CMFS_ISSUE_JOURNAL_REPLAY) ADD("%sjournal needs recovery", u ? "; " : "");
    if (f->issues & CMFS_ISSUE_ERRORS) ADD("%serrors recorded", u ? "; " : "");
    if ((f->issues & CMFS_ISSUE_DIRTY) && !(to_le16(sb->state) & ST_VALID)) ADD("%snot cleanly unmounted", u ? "; " : "");
    if (f->orphans || (to_le16(sb->state) & ST_ORPHAN)) ADD("%sorphan inodes pending", u ? "; " : "");
    if (f->issues & CMFS_ISSUE_RO_FEATURES) {
        feature_names(feats, sizeof feats, f->ro_in, f->ro_ro, f->ro_c);
        ADD("%sread-only features (%s)", u ? "; " : "", feats);
    }
#undef ADD
    if (u) cmfs_detail(a, "%s: %s; read-only until e2fsck or Linux handles it.", fmt, why);
    else if (f->issues & CMFS_ISSUE_NEEDS_CHECK)
        cmfs_detail(a, "%s: mount count or check interval reached; a check with e2fsck is advised.", fmt);
}

/* ---------------------------------------------------------------------------------------
 * Probe and assess
 * ------------------------------------------------------------------------------------- */

static int ext_probe(const cmfs_device *dev, cmfs_probe_info *info) {
    struct ext4_sblock sb;
    if (read_sb(dev, &sb)) return -EINVAL;
    if (to_le32(sb.log_block_size) > 6) return -EINVAL;
    if (to_le32(sb.features_incompatible) & I_JOURNAL_DEV) return -EINVAL; /* an external journal */
    if (!to_le32(sb.inodes_count) || !to_le32(sb.blocks_per_group)) return -EINVAL;
    info->format = sb_format(&sb);
    size_t n = 0;
    while (n < sizeof sb.volume_name && sb.volume_name[n]) n++;
    memcpy(info->label, sb.volume_name, n);
    info->label[n] = 0;
    const uint8_t *u = sb.uuid;
    snprintf(info->uuid, sizeof info->uuid,
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
    info->block_size = 1024u << to_le32(sb.log_block_size);
    info->size_bytes = sb_blocks(&sb) * info->block_size;
    return 0;
}

static int ext_assess(const cmfs_device *dev, cmfs_assessment *out) {
    struct ext4_sblock sb;
    int rc = read_sb(dev, &sb);
    if (rc) return rc;
    sb_facts f;
    sb_classify(dev, &sb, &f);
    out->issues |= f.issues;
    out->can_mount = f.can_mount;
    out->can_write = f.can_write;
    facts_detail(&sb, &f, out);
    return 0;
}

/* ---------------------------------------------------------------------------------------
 * Block device over cmfs_device
 * ------------------------------------------------------------------------------------- */

static int bd_open(struct ext4_blockdev *bd) { (void)bd; return EOK; }
static int bd_close(struct ext4_blockdev *bd) { (void)bd; return EOK; }

static int bd_bread(struct ext4_blockdev *bd, void *buf, uint64_t blk, uint32_t cnt) {
    ext_vol *v = bd->bdif->p_user;
    uint64_t ph = bd->bdif->ph_bsize;
    return cmfs_dev_pread(v->dev, blk * ph, buf, (size_t)cnt * ph) ? EIO : EOK;
}

static int bd_bwrite(struct ext4_blockdev *bd, const void *buf, uint64_t blk, uint32_t cnt) {
    ext_vol *v = bd->bdif->p_user;
    /* A read-only mount never writes. lwext4 still dirties cached blocks in a few places
     * (initialising uninitialised group bitmaps in memory); those writes are dropped. */
    if (v->ro) return EOK;
    uint64_t ph = bd->bdif->ph_bsize;
    if (cmfs_dev_pwrite(v->dev, blk * ph, buf, (size_t)cnt * ph)) {
        v->io_failed = 1;
        return EIO;
    }
    return EOK;
}

/* Direct data I/O. */
static int dev_read(ext_vol *v, uint64_t off, void *buf, size_t len) {
    return cmfs_dev_pread(v->dev, off, buf, len) ? -EIO : 0;
}

static int dev_write(ext_vol *v, uint64_t off, const void *buf, size_t len) {
    if (v->ro) return -EROFS;
    if (cmfs_dev_pwrite(v->dev, off, buf, len)) {
        v->io_failed = 1;
        return -EIO;
    }
    return 0;
}

/* ---------------------------------------------------------------------------------------
 * Mount / unmount
 * ------------------------------------------------------------------------------------- */

static void now_ts(struct timespec *t) { clock_gettime(CLOCK_REALTIME, t); }

static time_t mono_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec;
}


static int write_sb(ext_vol *v) {
    return lw(ext4_sb_write(&v->bd, &v->fs->sb));
}

/* Free counts from the group descriptors, read without lwext4's side effect of
 * initialising uninitialised groups. */
static uint64_t desc_block(ext_vol *v, uint32_t bgid) {
    struct ext4_sblock *sb = &v->fs->sb;
    uint32_t dpb = v->bs / ext4_sb_get_desc_size(sb);
    uint32_t nr = bgid / dpb;
    uint32_t first = to_le32(sb->first_data_block);
    if (!(to_le32(sb->features_incompatible) & I_META_BG) || nr < to_le32(sb->first_meta_bg))
        return (uint64_t)first + 1 + nr;
    uint32_t bg = nr * dpb;
    uint64_t has_super = ext4_sb_is_super_in_bg(sb, bg) ? 1 : 0;
    return has_super + (uint64_t)bg * to_le32(sb->blocks_per_group) + first;
}

static int read_desc(ext_vol *v, uint32_t bgid, struct ext4_bgroup *out) {
    struct ext4_sblock *sb = &v->fs->sb;
    uint32_t dsz = ext4_sb_get_desc_size(sb);
    uint32_t dpb = v->bs / dsz;
    struct ext4_block b;
    int r = ext4_trans_block_get(&v->bd, &b, desc_block(v, bgid));
    if (r) return lw(r);
    memset(out, 0, sizeof *out);
    memcpy(out, b.data + (bgid % dpb) * dsz, dsz < sizeof *out ? dsz : sizeof *out);
    ext4_block_set(&v->bd, &b);
    return 0;
}

static int recount_free(ext_vol *v) {
    struct ext4_sblock *sb = &v->fs->sb;
    uint32_t groups = ext4_block_group_cnt(sb);
    uint64_t fb = 0, fi = 0;
    for (uint32_t g = 0; g < groups; g++) {
        struct ext4_bgroup bg;
        int rc = read_desc(v, g, &bg);
        if (rc) return rc;
        fb += ext4_bg_get_free_blocks_count(&bg, sb);
        fi += ext4_bg_get_free_inodes_count(&bg, sb);
    }
    ext4_sb_set_free_blocks_cnt(sb, fb);
    ext4_set32(sb, free_inodes_count, (uint32_t)fi);
    return 0;
}

static void vol_free(ext_vol *v) {
    if (!v) return;
    if (v->mp) ext4_cm_mp_free(v->mp);
    free(v->ph_buf);
    free(v->zero);
    free(v);
}

static int vol_open(const cmfs_device *dev, int ro, ext_vol **out) {
    *out = NULL;
    struct ext4_sblock raw;
    int rc = read_sb(dev, &raw);
    if (rc) return rc;
    if (sb_insane(&raw)) return -EINVAL;
    uint32_t bs = 1024u << to_le32(raw.log_block_size);

    ext_vol *v = calloc(1, sizeof *v);
    if (!v) return -ENOMEM;
    v->dev = dev;
    v->ro = ro;
    v->bs = bs;
    uint32_t ph = dev->sector_size ? dev->sector_size : 512;
    if (ph > bs || bs % ph) ph = 512; /* cmfs_dev_* does the read-modify-write */
    v->ph_buf = malloc(ph);
    v->zero = calloc(1, bs);
    v->mp = ext4_cm_mp_alloc();
    if (!v->ph_buf || !v->zero || !v->mp) { vol_free(v); return -ENOMEM; }

    v->iface.open = bd_open;
    v->iface.bread = bd_bread;
    v->iface.bwrite = bd_bwrite;
    v->iface.close = bd_close;
    v->iface.ph_bsize = ph;
    v->iface.ph_bcnt = dev->size_bytes / ph;
    v->iface.ph_bbuf = v->ph_buf;
    v->iface.p_user = v;
    v->bd.bdif = &v->iface;
    v->bd.part_offset = 0;
    v->bd.part_size = v->iface.ph_bcnt * ph;

    int r = ext4_cm_mount(v->mp, &v->bd, ro ? true : false, CACHE_BYTES);
    if (r) { vol_free(v); return lw(r) == -ENOTSUP ? -EINVAL : lw(r); }
    v->mounted = 1;
    v->fs = ext4_cm_mp_fs(v->mp);
    v->inode_size = to_le32(v->fs->sb.rev_level) == 0 ? 128 : ext4_get16(&v->fs->sb, inode_size);
    rc = recount_free(v);
    if (rc) { ext4_cm_umount(v->mp); vol_free(v); return rc; }
    *out = v;
    return 0;
}

static void vol_close(ext_vol *v) {
    if (v->mounted) ext4_cm_umount(v->mp);
    v->mounted = 0;
    vol_free(v);
}

static int ext_mount(cmfs_volume *vol, int flags, cmfs_assessment *assessment) {
    (void)flags;
    int ro = vol->readonly;
    if (!ro && assessment && !assessment->can_write) return -EROFS;
    ext_vol *v;
    int rc = vol_open(vol->dev, ro, &v);
    if (rc) return rc;
    if (!ro) {
        /* Mark the volume in use before anything else reaches the disk. */
        struct ext4_sblock *sb = &v->fs->sb;
        struct timespec now;
        now_ts(&now);
        ext4_set16(sb, state, (uint16_t)(ext4_get16(sb, state) & ~ST_VALID));
        ext4_set16(sb, mount_count, (uint16_t)(ext4_get16(sb, mount_count) + 1));
        ext4_set32(sb, mount_time, (uint32_t)now.tv_sec);
        ext4_set32(sb, write_time, (uint32_t)now.tv_sec);
        rc = write_sb(v);
        if (!rc) rc = cmfs_dev_flush(v->dev) ? -EIO : 0;
        if (rc) {
            v->ro = 1; /* nothing more may reach the disk */
            vol_close(v);
            return rc;
        }
    }
    v->last_flush = mono_now();
    vol->priv = v;
    vol->root = EXT4_INODE_ROOT_INDEX;
    vol->case_sensitive = 1;
    vol->readonly = ro;
    return 0;
}

static int ext_sync(cmfs_volume *vol) {
    ext_vol *v = vol->priv;
    if (v->ro) return 0;
    int rc = lw(ext4_cm_flush(v->mp));
    v->last_flush = mono_now();
    if (!rc) {
        struct timespec now;
        now_ts(&now);
        ext4_set32(&v->fs->sb, write_time, (uint32_t)now.tv_sec);
        rc = write_sb(v); /* still marked in use */
    }
    return rc;
}

static int ext_unmount(cmfs_volume *vol) {
    ext_vol *v = vol->priv;
    int rc = 0;
    if (!v->ro) {
        rc = lw(ext4_cm_flush(v->mp));
        /* Everything else must be on the disk before the superblock says "clean". */
        if (!rc && cmfs_dev_flush(v->dev)) rc = -EIO;
        if (!rc && !v->io_failed && !v->uncertain) {
            struct ext4_sblock *sb = &v->fs->sb;
            struct timespec now;
            now_ts(&now);
            ext4_set16(sb, state, (uint16_t)(ext4_get16(sb, state) | ST_VALID));
            ext4_set32(sb, write_time, (uint32_t)now.tv_sec);
            rc = write_sb(v);
        } else if (!rc) {
            rc = -EIO;
        }
    }
    vol_close(v);
    vol->priv = NULL;
    return rc;
}

static int ext_label(cmfs_volume *vol, char *buf, size_t size) {
    ext_vol *v = vol->priv;
    if (!size) return -ERANGE;
    size_t n = 0;
    while (n < sizeof v->fs->sb.volume_name && v->fs->sb.volume_name[n]) n++;
    if (n >= size) n = size - 1;
    memcpy(buf, v->fs->sb.volume_name, n);
    buf[n] = 0;
    return 0;
}

static uint64_t max_file_size(ext_vol *v, int extents) {
    struct ext4_sblock *sb = &v->fs->sb;
    uint64_t blocks;
    if (extents) blocks = 0xFFFFFFFFull - 1;
    else blocks = v->fs->inode_block_limits[3];
    uint64_t bytes = blocks * v->bs;
    if (!ext4_sb_feature_ro_com(sb, R_HUGE_FILE)) {
        uint64_t cap = (0xFFFFFFFFull * 512) - 64ull * v->bs; /* i_blocks is 32 bits of 512-byte units */
        if (bytes > cap) bytes = cap;
    }
    if (to_le32(sb->rev_level) == 0 && bytes > 0x7FFFFFFFull) bytes = 0x7FFFFFFFull;
    return bytes;
}

static int ext_statfs(cmfs_volume *vol, cmfs_statfs *out) {
    ext_vol *v = vol->priv;
    struct ext4_sblock *sb = &v->fs->sb;
    memset(out, 0, sizeof *out);
    out->block_size = v->bs;
    out->total_blocks = ext4_sb_get_blocks_cnt(sb);
    out->free_blocks = ext4_sb_get_free_blocks_cnt(sb);
    uint64_t r = sb_r_blocks(sb);
    out->avail_blocks = out->free_blocks > r ? out->free_blocks - r : 0;
    out->total_files = ext4_get32(sb, inodes_count);
    out->free_files = ext4_get32(sb, free_inodes_count);
    out->max_name_len = 255;
    out->max_file_size = max_file_size(v, ext4_sb_feature_incom(sb, I_EXTENTS));
    return 0;
}

/* ---------------------------------------------------------------------------------------
 * Inodes
 * ------------------------------------------------------------------------------------- */

static uint32_t i_mode(struct ext4_inode *in) { return to_le16(in->mode); }
static uint32_t i_flags(struct ext4_inode *in) { return to_le32(in->flags); }
static int is_dir(struct ext4_inode *in) { return (i_mode(in) & S_IFMT_) == S_IFDIR_; }
static int is_reg(struct ext4_inode *in) { return (i_mode(in) & S_IFMT_) == S_IFREG_; }
static int is_lnk(struct ext4_inode *in) { return (i_mode(in) & S_IFMT_) == S_IFLNK_; }

static uint64_t i_size(ext_vol *v, struct ext4_inode *in) {
    uint64_t s = to_le32(in->size_lo);
    if (is_reg(in) || (is_dir(in) && ext4_sb_feature_incom(&v->fs->sb, I_LARGEDIR)))
        s |= (uint64_t)to_le32(in->size_hi) << 32;
    return s;
}

static int uses_extents(ext_vol *v, struct ext4_inode *in) {
    return ext4_sb_feature_incom(&v->fs->sb, I_EXTENTS) && (i_flags(in) & IF_EXTENTS);
}

static uint16_t i_extra(ext_vol *v, struct ext4_inode *in) {
    if (v->inode_size <= 128) return 0;
    uint16_t e = to_le16(in->extra_isize);
    if (128u + e > v->inode_size) return 0;
    return e;
}

/* Fields in the extra part exist when extra_isize covers their end (offsets from 128). */
enum { X_CTIME = 8, X_MTIME = 12, X_ATIME = 16, X_CRTIME = 20, X_CRTIME_EXTRA = 24 };

static void decode_time(uint32_t lo, const uint32_t *extra, struct timespec *ts) {
    int64_t sec = (int32_t)lo;
    long nsec = 0;
    if (extra) {
        uint32_t e = to_le32(*extra);
        sec += (int64_t)(e & 3) << 32;
        nsec = (long)(e >> 2);
        if (nsec >= 1000000000L) nsec = 0;
    }
    ts->tv_sec = (time_t)sec;
    ts->tv_nsec = nsec;
}

static uint32_t encode_extra(const struct timespec *ts) {
    int64_t sec = (int64_t)ts->tv_sec;
    uint32_t epoch = (uint32_t)(((sec - (int32_t)sec) >> 32) & 3);
    uint32_t nsec = (ts->tv_nsec >= 0 && ts->tv_nsec < 1000000000L) ? (uint32_t)ts->tv_nsec : 0;
    return to_le32(epoch | nsec << 2);
}

enum { T_ATIME, T_MTIME, T_CTIME, T_CRTIME };

static void set_time(ext_vol *v, struct ext4_inode *in, int which, const struct timespec *ts) {
    uint16_t ex = i_extra(v, in);
    uint32_t lo = to_le32((uint32_t)(int32_t)ts->tv_sec);
    switch (which) {
    case T_ATIME: in->access_time = lo; if (ex >= X_ATIME) in->atime_extra = encode_extra(ts); break;
    case T_MTIME: in->modification_time = lo; if (ex >= X_MTIME) in->mtime_extra = encode_extra(ts); break;
    case T_CTIME: in->change_inode_time = lo; if (ex >= X_CTIME) in->ctime_extra = encode_extra(ts); break;
    case T_CRTIME:
        if (ex >= X_CRTIME) in->crtime = lo;
        if (ex >= X_CRTIME_EXTRA) in->crtime_extra = encode_extra(ts);
        break;
    }
}

static uint32_t i_uid(struct ext4_inode *in) {
    return (uint32_t)to_le16(in->uid) | (uint32_t)to_le16(in->osd2.linux2.uid_high) << 16;
}
static uint32_t i_gid(struct ext4_inode *in) {
    return (uint32_t)to_le16(in->gid) | (uint32_t)to_le16(in->osd2.linux2.gid_high) << 16;
}
static void set_uid(struct ext4_inode *in, uint32_t u) {
    in->uid = to_le16((uint16_t)u);
    in->osd2.linux2.uid_high = to_le16((uint16_t)(u >> 16));
}
static void set_gid(struct ext4_inode *in, uint32_t g) {
    in->gid = to_le16((uint16_t)g);
    in->osd2.linux2.gid_high = to_le16((uint16_t)(g >> 16));
}

static uint32_t mode_type(uint32_t mode) {
    switch (mode & S_IFMT_) {
    case 0100000: return CMFS_T_FILE;
    case 0040000: return CMFS_T_DIR;
    case 0120000: return CMFS_T_SYMLINK;
    case 0010000: return CMFS_T_FIFO;
    case 0020000: return CMFS_T_CHR;
    case 0060000: return CMFS_T_BLK;
    case 0140000: return CMFS_T_SOCK;
    default: return CMFS_T_UNKNOWN;
    }
}

static uint32_t dirent_type(uint8_t t) {
    switch (t) {
    case EXT4_DE_REG_FILE: return CMFS_T_FILE;
    case EXT4_DE_DIR: return CMFS_T_DIR;
    case EXT4_DE_CHRDEV: return CMFS_T_CHR;
    case EXT4_DE_BLKDEV: return CMFS_T_BLK;
    case EXT4_DE_FIFO: return CMFS_T_FIFO;
    case EXT4_DE_SOCK: return CMFS_T_SOCK;
    case EXT4_DE_SYMLINK: return CMFS_T_SYMLINK;
    default: return CMFS_T_UNKNOWN;
    }
}

/* Loads an inode that is in use. Freed or out-of-range inodes are -ENOENT. */
static int get_ref(ext_vol *v, cmfs_ino ino, struct ext4_inode_ref *ref) {
    if (ino < 1 || ino > ext4_get32(&v->fs->sb, inodes_count)) return -ENOENT;
    int r = ext4_fs_get_inode_ref(v->fs, (uint32_t)ino, ref);
    if (r) return lw(r);
    if (ext4_inode_get_links_cnt(ref->inode) == 0 || i_mode(ref->inode) == 0) {
        ext4_fs_put_inode_ref(ref);
        return -ENOENT;
    }
    return 0;
}

static int put_ref(struct ext4_inode_ref *ref) { return lw(ext4_fs_put_inode_ref(ref)); }

static void fill_attr(ext_vol *v, struct ext4_inode_ref *ref, cmfs_attr *a) {
    struct ext4_inode *in = ref->inode;
    uint16_t ex = i_extra(v, in);
    memset(a, 0, sizeof *a);
    a->ino = ref->index;
    uint32_t mode = i_mode(in);
    a->type = mode_type(mode);
    a->mode = mode & 07777;
    a->nlink = ext4_inode_get_links_cnt(in);
    a->uid = i_uid(in);
    a->gid = i_gid(in);
    uint32_t f = i_flags(in);
    if (f & IF_IMMUTABLE) a->flags |= CMFS_FLAG_IMMUTABLE;
    if (f & IF_APPEND) a->flags |= CMFS_FLAG_APPEND;
    if (f & IF_NODUMP) a->flags |= CMFS_FLAG_NODUMP;
    a->size = i_size(v, in);
    a->alloc_size = ext4_inode_get_blocks_count(&v->fs->sb, in) * 512;
    if (a->type == CMFS_T_FILE && a->alloc_size < a->size) a->flags |= CMFS_FLAG_SPARSE;
    a->generation = ext4_inode_get_generation(in);
    decode_time(to_le32(in->access_time), ex >= X_ATIME ? &in->atime_extra : NULL, &a->atime);
    decode_time(to_le32(in->modification_time), ex >= X_MTIME ? &in->mtime_extra : NULL, &a->mtime);
    decode_time(to_le32(in->change_inode_time), ex >= X_CTIME ? &in->ctime_extra : NULL, &a->ctime);
    if (ex >= X_CRTIME)
        decode_time(to_le32(in->crtime), ex >= X_CRTIME_EXTRA ? &in->crtime_extra : NULL, &a->btime);
}

static int ext_getattr(cmfs_volume *vol, cmfs_ino ino, cmfs_attr *out) {
    ext_vol *v = vol->priv;
    struct ext4_inode_ref ref;
    int rc = get_ref(v, ino, &ref);
    if (rc) return rc;
    fill_attr(v, &ref, out);
    return put_ref(&ref);
}

static int attr_of(ext_vol *v, uint32_t ino, cmfs_attr *out) {
    if (!out) return 0;
    struct ext4_inode_ref ref;
    int rc = get_ref(v, ino, &ref);
    if (rc) return rc;
    fill_attr(v, &ref, out);
    return put_ref(&ref);
}

static void touch(ext_vol *v, struct ext4_inode_ref *ref, int mtime) {
    struct timespec now;
    now_ts(&now);
    set_time(v, ref->inode, T_CTIME, &now);
    if (mtime) set_time(v, ref->inode, T_MTIME, &now);
    ref->dirty = true;
}

/* ---------------------------------------------------------------------------------------
 * Block mapping and file data
 * ------------------------------------------------------------------------------------- */

/* Maps lblk. create == 0: *pblk is 0 for a hole or an unwritten extent, and *cnt is how
 * many blocks the answer holds for (at least 1). create != 0: allocates; the cache is
 * invalidated for the returned blocks, which the caller then writes in full. */
static int map_blocks(ext_vol *v, struct ext4_inode_ref *ref, uint64_t lblk, uint32_t max, int create,
                      uint64_t hint, uint64_t *pblk, uint32_t *cnt) {
    *pblk = 0;
    *cnt = 1;
    if (max == 0) max = 1;
    if (uses_extents(v, ref->inode)) {
        if (lblk >= 0xFFFFFFFFull) return -EFBIG;
        if (lblk + max > 0xFFFFFFFFull) max = (uint32_t)(0xFFFFFFFFull - lblk);
        ext4_fsblk_t res = 0;
        uint32_t c = 0;
        int r = ext4_extent_get_blocks(ref, (ext4_lblk_t)lblk, max, &res, create ? true : false, &c);
        if (r) return lw(r);
        *pblk = res;
        *cnt = c ? c : 1;
        if (create && !res) return -EIO;
    } else {
        if (lblk >= v->fs->inode_block_limits[3]) return -EFBIG;
        ext4_fsblk_t res = 0;
        if (i_size(v, ref->inode) > 0 || create) {
            /* lwext4 reports a hole for every block of an empty file; ask it only when
             * blocks can exist, then handle size 0 for creation below. */
            if (i_size(v, ref->inode) > 0) {
                int r = ext4_fs_get_inode_dblk_idx(ref, (ext4_lblk_t)lblk, &res, false);
                if (r) return lw(r);
            } else {
                /* An empty block-mapped file can still have blocks we allocated earlier
                 * in this same write: look at the map directly. */
                ext4_set32(ref->inode, size_lo, 1);
                int r = ext4_fs_get_inode_dblk_idx(ref, (ext4_lblk_t)lblk, &res, false);
                ref->inode->size_lo = 0;
                if (r) return lw(r);
            }
        }
        if (!res && create) {
            ext4_fsblk_t goal = hint;
            if (!goal) {
                int r = ext4_fs_indirect_find_goal(ref, &goal);
                if (r) return lw(r);
            }
            int r = ext4_balloc_alloc_block(ref, goal, &res);
            if (r) return lw(r);
            r = ext4_fs_set_inode_data_block_index(ref, (ext4_lblk_t)lblk, res);
            if (r) {
                ext4_balloc_free_block(ref, res);
                return lw(r);
            }
            ref->dirty = true;
        }
        *pblk = res;
        *cnt = 1;
    }
    if (create) ext4_bcache_invalidate_lba(v->bd.bc, *pblk, *cnt);
    return 0;
}

static int data_read(ext_vol *v, struct ext4_inode_ref *ref, uint64_t off, void *buf, size_t len, size_t *done) {
    uint64_t size = i_size(v, ref->inode);
    *done = 0;
    if (off >= size || len == 0) return 0;
    if (len > size - off) len = (size_t)(size - off);
    uint8_t *p = buf;
    uint64_t bs = v->bs;
    uint64_t pos = off;
    size_t left = len;
    /* pending device read */
    uint64_t run_off = 0;
    uint8_t *run_dst = NULL;
    size_t run_len = 0;
    while (left) {
        uint64_t lblk = pos / bs;
        uint32_t in = (uint32_t)(pos % bs);
        uint64_t want = (left + in + bs - 1) / bs;
        uint64_t pb;
        uint32_t cnt;
        int rc = map_blocks(v, ref, lblk, want > 65536 ? 65536 : (uint32_t)want, 0, 0, &pb, &cnt);
        if (rc) return rc;
        uint64_t span = (uint64_t)cnt * bs - in;
        size_t n = span < left ? (size_t)span : left;
        if (pb) {
            uint64_t doff = pb * bs + in;
            if (run_len && run_off + run_len == doff && run_dst + run_len == p) {
                run_len += n;
            } else {
                if (run_len && (rc = dev_read(v, run_off, run_dst, run_len))) return rc;
                run_off = doff;
                run_dst = p;
                run_len = n;
            }
            if (run_len >= (8u << 20)) {
                if ((rc = dev_read(v, run_off, run_dst, run_len))) return rc;
                run_len = 0;
            }
        } else {
            memset(p, 0, n);
        }
        p += n;
        pos += n;
        left -= n;
    }
    if (run_len) {
        int rc = dev_read(v, run_off, run_dst, run_len);
        if (rc) return rc;
    }
    *done = len;
    return 0;
}

static int set_size(ext_vol *v, struct ext4_inode_ref *ref, uint64_t size) {
    struct ext4_sblock *sb = &v->fs->sb;
    if (size > 0x7FFFFFFFull && !ext4_sb_feature_ro_com(sb, R_LARGE_FILE)) {
        if (to_le32(sb->rev_level) == 0) return -EFBIG;
        ext4_set32(sb, features_read_only, ext4_get32(sb, features_read_only) | R_LARGE_FILE);
    }
    ext4_inode_set_size(ref->inode, size);
    ref->dirty = true;
    return 0;
}

static int data_write(ext_vol *v, struct ext4_inode_ref *ref, uint64_t off, const void *buf, size_t len,
                      size_t *done) {
    const uint8_t *p = buf;
    uint64_t bs = v->bs;
    uint64_t pos = off;
    size_t left = len;
    uint64_t hint = 0;
    int rc = 0;
    /* pending device write of whole blocks */
    uint64_t run_pb = 0;
    uint64_t run_n = 0;
    const uint8_t *run_src = NULL;
    uint64_t end_ok = off; /* everything before this is on the device */
    *done = 0;

#define FLUSH_RUN()                                                                     \
    do {                                                                                \
        if (run_n) {                                                                    \
            uint64_t n_ = run_n;                                                        \
            run_n = 0;                                                                  \
            rc = dev_write(v, run_pb * bs, run_src, (size_t)(n_ * bs));                \
            if (rc) goto out;                                                           \
            end_ok += n_ * bs;                                                          \
        }                                                                               \
    } while (0)

    while (left) {
        uint64_t lblk = pos / bs;
        uint32_t in = (uint32_t)(pos % bs);
        if (in || left < bs) {
            FLUSH_RUN();
            size_t n = bs - in < left ? (size_t)(bs - in) : left;
            uint64_t pb;
            uint32_t cnt;
            rc = map_blocks(v, ref, lblk, 1, 0, 0, &pb, &cnt);
            if (rc) goto out;
            if (pb) {
                rc = dev_write(v, pb * bs + in, p, n);
                if (rc) goto out;
            } else {
                rc = map_blocks(v, ref, lblk, 1, 1, hint, &pb, &cnt);
                if (rc) goto out;
                /* A fresh block: write all of it so no old disk contents show through. */
                uint8_t *blk = malloc(bs);
                if (!blk) { rc = -ENOMEM; goto out; }
                memset(blk, 0, bs);
                memcpy(blk + in, p, n);
                rc = dev_write(v, pb * bs, blk, bs);
                free(blk);
                if (rc) goto out;
            }
            hint = pb + 1;
            p += n;
            pos += n;
            left -= n;
            end_ok = pos;
        } else {
            uint64_t want = left / bs;
            if (want > 65536) want = 65536;
            uint64_t pb;
            uint32_t cnt;
            rc = map_blocks(v, ref, lblk, (uint32_t)want, 1, hint, &pb, &cnt);
            if (rc) goto out;
            if (cnt > want) cnt = (uint32_t)want;
            if (run_n && run_pb + run_n == pb) {
                run_n += cnt;
            } else {
                FLUSH_RUN();
                run_pb = pb;
                run_n = cnt;
                run_src = p;
            }
            hint = pb + cnt;
            p += (size_t)cnt * bs;
            pos += (uint64_t)cnt * bs;
            left -= (size_t)cnt * bs;
            if (run_n * bs >= (8u << 20)) FLUSH_RUN();
        }
    }
    FLUSH_RUN();
out:
    /* Blocks already mapped must hold their data before the size covers them, also
     * when a later allocation failed (ENOSPC). */
    if (run_n) {
        int frc = dev_write(v, run_pb * bs, run_src, (size_t)(run_n * bs));
        if (!frc) end_ok += run_n * bs;
        else if (!rc) rc = frc;
        run_n = 0;
    }
#undef FLUSH_RUN
    if (end_ok > off) {
        *done = (size_t)(end_ok - off);
        if (end_ok > i_size(v, ref->inode)) {
            int src = set_size(v, ref, end_ok);
            if (!rc) rc = src;
        }
    }
    ref->dirty = true;
    return rc;
}

/* Zeroes the bytes of the block holding `size` that lie after it, so a later grow
 * reads zeros. */
static int zero_tail(ext_vol *v, struct ext4_inode_ref *ref, uint64_t size) {
    uint32_t in = (uint32_t)(size % v->bs);
    if (!in) return 0;
    uint64_t pb;
    uint32_t cnt;
    int rc = map_blocks(v, ref, size / v->bs, 1, 0, 0, &pb, &cnt);
    if (rc || !pb) return rc;
    return dev_write(v, pb * v->bs + in, v->zero, v->bs - in);
}

/* ---------------------------------------------------------------------------------------
 * Directories
 * ------------------------------------------------------------------------------------- */

static int dots(const uint8_t *n, size_t len) {
    return (len == 1 && n[0] == '.') || (len == 2 && n[0] == '.' && n[1] == '.');
}

/* Walks every entry; cb returns nonzero to stop (its value is returned). */
typedef int (*dir_walk_cb)(void *ctx, struct ext4_dir_en *de, uint64_t off);

static int dir_walk(ext_vol *v, struct ext4_inode_ref *dir, uint64_t start, dir_walk_cb cb, void *ctx) {
    uint64_t size = to_le32(dir->inode->size_lo);
    if (start >= size) return 0;
    start -= start % v->bs;
    struct ext4_dir_iter it;
    int r = ext4_dir_iterator_init(&it, dir, start);
    if (r) { ext4_dir_iterator_fini(&it); return lw(r); }
    int rc = 0;
    while (it.curr) {
        uint16_t rl = ext4_dir_en_get_entry_len(it.curr);
        if (rl < 8 || (rl & 3)) { rc = -EIO; break; }
        rc = cb(ctx, it.curr, it.curr_off);
        if (rc) break;
        r = ext4_dir_iterator_next(&it);
        if (r) { rc = lw(r); break; }
    }
    ext4_dir_iterator_fini(&it);
    return rc;
}

typedef struct find_ctx {
    ext_vol *v;
    const char *name;
    size_t len;
    uint32_t ino;
    uint8_t type;
} find_ctx;

static int find_cb(void *ctx, struct ext4_dir_en *de, uint64_t off) {
    (void)off;
    find_ctx *f = ctx;
    if (!ext4_dir_en_get_inode(de)) return 0;
    size_t nl = ext4_dir_en_get_name_len(&f->v->fs->sb, de);
    if (nl != f->len || memcmp(de->name, f->name, nl)) return 0;
    f->ino = ext4_dir_en_get_inode(de);
    f->type = ext4_dir_en_get_inode_type(&f->v->fs->sb, de);
    return 1;
}

/* Exact byte lookup. -ENOENT if absent. */
static int dir_find(ext_vol *v, struct ext4_inode_ref *dir, const char *name, size_t len, uint32_t *ino,
                    uint8_t *type) {
    if (len == 0 || len > 255) return -ENOENT;
    uint32_t f = i_flags(dir->inode);
    int indexed = ext4_sb_feature_com(&v->fs->sb, EXT4_FCOM_DIR_INDEX) && (f & IF_INDEX);
    if (indexed && !(f & (IF_CASEFOLD | IF_ENCRYPT))) {
        struct ext4_dir_search_result res;
        res.block.lb_id = 0;
        res.dentry = NULL;
        int r = ext4_dir_dx_find_entry(&res, dir, (uint32_t)len, name);
        if (r == EOK) {
            *ino = ext4_dir_en_get_inode(res.dentry);
            if (type) *type = ext4_dir_en_get_inode_type(&v->fs->sb, res.dentry);
            ext4_dir_destroy_result(dir, &res);
            return 0;
        }
        ext4_dir_destroy_result(dir, &res);
        if (r != EXT4_ERR_BAD_DX_DIR) return r == ENOENT ? -ENOENT : lw(r);
        /* A damaged index: fall back to a linear scan, without "repairing" it. */
    }
    find_ctx fc = { v, name, len, 0, 0 };
    int rc = dir_walk(v, dir, 0, find_cb, &fc);
    if (rc < 0) return rc;
    if (!fc.ino) return -ENOENT;
    *ino = fc.ino;
    if (type) *type = fc.type;
    return 0;
}

typedef struct parent_ctx { ext_vol *v; uint32_t ino; } parent_ctx;

static int parent_cb(void *ctx, struct ext4_dir_en *de, uint64_t off) {
    (void)off;
    parent_ctx *p = ctx;
    size_t nl = ext4_dir_en_get_name_len(&p->v->fs->sb, de);
    if (nl == 2 && de->name[0] == '.' && de->name[1] == '.') {
        p->ino = ext4_dir_en_get_inode(de);
        return 1;
    }
    return 0;
}

/* ".." is the second entry of block 0, in linear and indexed directories alike. */
static int dir_parent(ext_vol *v, uint32_t dir, uint32_t *parent) {
    struct ext4_inode_ref ref;
    int rc = get_ref(v, dir, &ref);
    if (rc) return rc;
    parent_ctx pc = { v, 0 };
    rc = dir_walk(v, &ref, 0, parent_cb, &pc);
    put_ref(&ref);
    if (rc < 0) return rc;
    if (!pc.ino) return -EIO;
    *parent = pc.ino;
    return 0;
}

static int ext_lookup(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen, cmfs_attr *out) {
    ext_vol *v = vol->priv;
    struct ext4_inode_ref d;
    int rc = get_ref(v, dir, &d);
    if (rc) return rc;
    if (!is_dir(d.inode)) { put_ref(&d); return -ENOTDIR; }
    if (i_flags(d.inode) & IF_ENCRYPT) { put_ref(&d); return -EACCES; }
    uint32_t ino = 0;
    rc = dir_find(v, &d, name, namelen, &ino, NULL);
    put_ref(&d);
    if (rc) return rc;
    return attr_of(v, ino, out);
}

typedef struct rd_ctx {
    ext_vol *v;
    uint64_t cookie;
    cmfs_readdir_cb cb;
    void *ctx;
} rd_ctx;

static int rd_cb(void *ctx, struct ext4_dir_en *de, uint64_t off) {
    rd_ctx *r = ctx;
    if (off < r->cookie) return 0;
    uint32_t ino = ext4_dir_en_get_inode(de);
    if (!ino) return 0;
    struct ext4_sblock *sb = &r->v->fs->sb;
    size_t nl = ext4_dir_en_get_name_len(sb, de);
    if (dots(de->name, nl)) return 0;
    uint32_t type = CMFS_T_UNKNOWN;
    if (ext4_sb_feature_incom(sb, I_FILETYPE)) type = dirent_type(ext4_dir_en_get_inode_type(sb, de));
    if (type == CMFS_T_UNKNOWN) {
        struct ext4_inode_ref c;
        if (ino <= ext4_get32(sb, inodes_count) && ext4_fs_get_inode_ref(r->v->fs, ino, &c) == EOK) {
            type = mode_type(i_mode(c.inode));
            ext4_fs_put_inode_ref(&c);
        }
    }
    uint64_t next = off + ext4_dir_en_get_entry_len(de);
    return r->cb(r->ctx, (const char *)de->name, nl, ino, type, off, next) ? 1 : 0;
}

static int ext_readdir(cmfs_volume *vol, cmfs_ino dir, uint64_t cookie, cmfs_readdir_cb cb, void *ctx) {
    ext_vol *v = vol->priv;
    struct ext4_inode_ref d;
    int rc = get_ref(v, dir, &d);
    if (rc) return rc;
    if (!is_dir(d.inode)) { put_ref(&d); return -ENOTDIR; }
    if (i_flags(d.inode) & IF_ENCRYPT) { put_ref(&d); return -EACCES; }
    rd_ctx r = { v, cookie, cb, ctx };
    rc = dir_walk(v, &d, cookie, rd_cb, &r);
    put_ref(&d);
    return rc < 0 ? rc : 0;
}

/* ---------------------------------------------------------------------------------------
 * Extended attributes (own implementation; see the header comment)
 * ------------------------------------------------------------------------------------- */

typedef struct xa_ent {
    uint8_t idx, nlen;
    char name[256];
    uint32_t vlen;
    uint32_t vinum;   /* ea_inode value (read-only file systems only) */
    uint8_t *val;
    int in_block;
} xa_ent;

typedef struct xa_set {
    xa_ent *e;
    int n, cap;
    uint64_t blk;
    uint32_t refcount;
} xa_set;

static void xa_free(xa_set *s) {
    for (int i = 0; i < s->n; i++) free(s->e[i].val);
    free(s->e);
    memset(s, 0, sizeof *s);
}

static int xa_push(xa_set *s, const xa_ent *e) {
    if (s->n == s->cap) {
        int cap = s->cap ? s->cap * 2 : 8;
        xa_ent *ne = realloc(s->e, (size_t)cap * sizeof *ne);
        if (!ne) return -ENOMEM;
        s->e = ne;
        s->cap = cap;
    }
    s->e[s->n++] = *e;
    return 0;
}

static int xa_parse(const uint8_t *first, const uint8_t *vbase, const uint8_t *end, int in_block, xa_set *s) {
    const uint8_t *e = first;
    while (e + 4 <= end && le32(e) != 0) {
        if (e + XA_ENTRY_SIZE > end) return -EIO;
        xa_ent x;
        memset(&x, 0, sizeof x);
        x.nlen = e[0];
        x.idx = e[1];
        uint16_t voffs = le16(e + 2);
        x.vinum = le32(e + 4);
        x.vlen = le32(e + 8);
        x.in_block = in_block;
        if (e + XA_ENTRY_SIZE + x.nlen > end) return -EIO;
        memcpy(x.name, e + XA_ENTRY_SIZE, x.nlen);
        if (!x.vinum && x.vlen) {
            if (vbase + voffs + x.vlen > end || vbase + voffs < first) return -EIO;
            x.val = malloc(x.vlen);
            if (!x.val) return -ENOMEM;
            memcpy(x.val, vbase + voffs, x.vlen);
        }
        int rc = xa_push(s, &x);
        if (rc) { free(x.val); return rc; }
        e += XA_LEN(x.nlen);
    }
    return 0;
}

/* The in-inode area: [128 + extra_isize, inode_size), magic first. */
static int ibody_room(ext_vol *v, struct ext4_inode *in, uint8_t **start, uint32_t *size) {
    if (v->inode_size <= 128) return 0;
    uint32_t ex = to_le16(in->extra_isize);
    if (128 + ex + 4 + XA_ENTRY_SIZE + 4 > v->inode_size) return 0;
    *start = (uint8_t *)in + 128 + ex;
    *size = v->inode_size - 128 - ex;
    return 1;
}

static int xa_load(ext_vol *v, struct ext4_inode_ref *ref, xa_set *s) {
    memset(s, 0, sizeof *s);
    uint8_t *ib;
    uint32_t isz;
    int rc;
    if (ibody_room(v, ref->inode, &ib, &isz) && le32(ib) == XA_MAGIC) {
        rc = xa_parse(ib + 4, ib + 4, ib + isz, 0, s);
        if (rc) { xa_free(s); return rc; }
    }
    uint64_t blk = ext4_inode_get_file_acl(ref->inode, &v->fs->sb);
    if (blk) {
        if (blk >= ext4_sb_get_blocks_cnt(&v->fs->sb)) { xa_free(s); return -EIO; }
        struct ext4_block b;
        int r = ext4_trans_block_get(&v->bd, &b, blk);
        if (r) { xa_free(s); return lw(r); }
        if (le32(b.data) != XA_MAGIC || le32(b.data + 8) != 1) {
            ext4_block_set(&v->bd, &b);
            xa_free(s);
            return -EIO;
        }
        s->blk = blk;
        s->refcount = le32(b.data + 4);
        rc = xa_parse(b.data + XA_BLOCK_HDR, b.data, b.data + v->bs, 1, s);
        ext4_block_set(&v->bd, &b);
        if (rc) { xa_free(s); return rc; }
    }
    return 0;
}

static uint32_t xa_hash(const xa_ent *x, const uint8_t *padded_val) {
    uint32_t h = 0;
    for (int i = 0; i < x->nlen; i++) h = (h << 5) ^ (h >> 27) ^ (uint8_t)x->name[i];
    if (x->vlen && padded_val) {
        for (uint32_t i = 0; i < XA_VSIZE(x->vlen) / 4; i++) h = (h << 16) ^ (h >> 16) ^ le32(padded_val + 4 * i);
    }
    return h;
}

static size_t xa_need(const xa_set *s, int in_block) {
    size_t need = 4; /* terminator */
    for (int i = 0; i < s->n; i++)
        if (s->e[i].in_block == in_block) need += XA_LEN(s->e[i].nlen) + (s->e[i].vinum ? 0 : XA_VSIZE(s->e[i].vlen));
    return need;
}

static int xa_cmp(const void *a, const void *b) {
    const xa_ent *x = a, *y = b;
    if (x->idx != y->idx) return x->idx - y->idx;
    if (x->nlen != y->nlen) return x->nlen - y->nlen;
    return memcmp(x->name, y->name, x->nlen);
}

/* Lays entries (in_block == which) out in [first, end); values packed from the end with
 * offsets relative to vbase. Returns the XOR-rotated block hash of the entries. */
static uint32_t xa_layout(xa_set *s, int which, uint8_t *first, uint8_t *vbase, uint8_t *end) {
    uint8_t *e = first;
    uint8_t *vend = end;
    uint32_t bhash = 0;
    int all_hashed = 1;
    for (int i = 0; i < s->n; i++) {
        xa_ent *x = &s->e[i];
        if (x->in_block != which) continue;
        uint16_t voffs = 0;
        uint8_t *vp = NULL;
        if (x->vlen && !x->vinum) {
            vend -= XA_VSIZE(x->vlen);
            memset(vend, 0, XA_VSIZE(x->vlen));
            memcpy(vend, x->val, x->vlen);
            voffs = (uint16_t)(vend - vbase);
            vp = vend;
        }
        e[0] = x->nlen;
        e[1] = x->idx;
        put16(e + 2, voffs);
        put32(e + 4, x->vinum);
        put32(e + 8, x->vlen);
        uint32_t h = xa_hash(x, vp);
        put32(e + 12, h);
        memcpy(e + XA_ENTRY_SIZE, x->name, x->nlen);
        if (!h) all_hashed = 0;
        bhash = (bhash << 16) ^ (bhash >> 16) ^ h;
        e += XA_LEN(x->nlen);
    }
    put32(e, 0);
    return all_hashed ? bhash : 0;
}

static void xa_block_csum(ext_vol *v, uint64_t blk, uint8_t *data) {
    if (!ext4_sb_feature_ro_com(&v->fs->sb, R_METADATA_CSUM)) return;
    put32(data + 16, 0);
    uint64_t le = to_le64(blk);
    uint32_t c = ext4_crc32c(ext4_sb_csum_seed(&v->fs->sb), &le, sizeof le);
    c = ext4_crc32c(c, data, v->bs);
    put32(data + 16, c);
}

static void adjust_iblocks(ext_vol *v, struct ext4_inode_ref *ref, int64_t delta_fs_blocks) {
    struct ext4_sblock *sb = &v->fs->sb;
    uint64_t cur = ext4_inode_get_blocks_count(sb, ref->inode);
    int64_t d = delta_fs_blocks * (int64_t)(v->bs / 512);
    uint64_t nv = (d < 0 && (uint64_t)(-d) > cur) ? 0 : (uint64_t)((int64_t)cur + d);
    ext4_inode_set_blocks_count(sb, ref->inode, nv);
    ref->dirty = true;
}

/* Drops this inode's use of its xattr block: decrements a shared block, frees a private
 * one. Clears i_file_acl. */
static int xa_release_block(ext_vol *v, struct ext4_inode_ref *ref) {
    uint64_t blk = ext4_inode_get_file_acl(ref->inode, &v->fs->sb);
    if (!blk) return 0;
    if (blk >= ext4_sb_get_blocks_cnt(&v->fs->sb)) return -EIO;
    struct ext4_block b;
    int r = ext4_trans_block_get(&v->bd, &b, blk);
    if (r) return lw(r);
    if (le32(b.data) != XA_MAGIC) { ext4_block_set(&v->bd, &b); return -EIO; }
    uint32_t refc = le32(b.data + 4);
    if (refc > 1) {
        put32(b.data + 4, refc - 1);
        xa_block_csum(v, blk, b.data);
        ext4_trans_set_block_dirty(b.buf);
        ext4_block_set(&v->bd, &b);
        adjust_iblocks(v, ref, -1);
    } else {
        ext4_block_set(&v->bd, &b);
        r = ext4_balloc_free_block(ref, blk);
        if (r) return lw(r);
    }
    ext4_inode_set_file_acl(ref->inode, &v->fs->sb, 0);
    ref->dirty = true;
    return 0;
}

static int xa_commit(ext_vol *v, struct ext4_inode_ref *ref, xa_set *s, int block_changed) {
    uint8_t *ib;
    uint32_t isz;
    if (ibody_room(v, ref->inode, &ib, &isz)) {
        memset(ib, 0, isz);
        int any = 0;
        for (int i = 0; i < s->n; i++) any |= !s->e[i].in_block;
        if (any) {
            put32(ib, XA_MAGIC);
            xa_layout(s, 0, ib + 4, ib + 4, ib + isz);
        }
        ref->dirty = true;
    }
    if (!block_changed) return 0;

    int nblock = 0;
    for (int i = 0; i < s->n; i++) nblock += s->e[i].in_block;
    if (nblock == 0) return s->blk ? xa_release_block(v, ref) : 0;

    qsort(s->e, (size_t)s->n, sizeof *s->e, xa_cmp);
    struct ext4_block b;
    int r;
    if (s->blk && s->refcount == 1) {
        r = ext4_trans_block_get(&v->bd, &b, s->blk);
        if (r) return lw(r);
    } else {
        ext4_fsblk_t goal = ext4_balloc_get_block_of_bgid(&v->fs->sb,
            (ref->index - 1) / ext4_get32(&v->fs->sb, inodes_per_group));
        ext4_fsblk_t nb = 0;
        r = ext4_balloc_alloc_block(ref, goal, &nb);
        if (r) return lw(r);
        r = ext4_trans_block_get_noread(&v->bd, &b, nb);
        if (r) { ext4_balloc_free_block(ref, nb); return lw(r); }
        if (s->blk) {
            /* Copy-on-write away from a shared block. */
            int rc = xa_release_block(v, ref);
            if (rc) { ext4_block_set(&v->bd, &b); ext4_balloc_free_block(ref, nb); return rc; }
        }
        ext4_inode_set_file_acl(ref->inode, &v->fs->sb, nb);
        ref->dirty = true;
        s->blk = nb;
        s->refcount = 1;
    }
    memset(b.data, 0, v->bs);
    put32(b.data, XA_MAGIC);
    put32(b.data + 4, 1);
    put32(b.data + 8, 1);
    uint32_t h = xa_layout(s, 1, b.data + XA_BLOCK_HDR, b.data, b.data + v->bs);
    put32(b.data + 12, h);
    xa_block_csum(v, s->blk, b.data);
    ext4_bcache_set_flag(b.buf, BC_UPTODATE);
    ext4_trans_set_block_dirty(b.buf);
    ext4_block_set(&v->bd, &b);
    return 0;
}

/* macOS name -> on-disk user.* suffix. */
static int xa_map_name(const char *name, const char **suf, size_t *slen) {
    size_t n = strlen(name);
    if (n >= 5 && !memcmp(name, "user.", 5)) { *suf = name + 5; *slen = n - 5; }
    else { *suf = name; *slen = n; }
    if (*slen == 0) return -EINVAL;
    if (*slen > 255) return -ENAMETOOLONG;
    return 0;
}

static int xa_find(const xa_set *s, const char *suf, size_t slen) {
    for (int i = 0; i < s->n; i++)
        if (s->e[i].idx == XA_INDEX_USER && s->e[i].nlen == slen && !memcmp(s->e[i].name, suf, slen)) return i;
    return -1;
}

static int ea_inode_read(ext_vol *v, uint32_t inum, void *buf, size_t len) {
    struct ext4_inode_ref r;
    if (inum < 1 || inum > ext4_get32(&v->fs->sb, inodes_count)) return -EIO;
    int e = ext4_fs_get_inode_ref(v->fs, inum, &r);
    if (e) return lw(e);
    size_t done = 0;
    int rc = data_read(v, &r, 0, buf, len, &done);
    ext4_fs_put_inode_ref(&r);
    if (!rc && done != len) rc = -EIO;
    return rc;
}

static int ext_getxattr(cmfs_volume *vol, cmfs_ino ino, const char *name, void *buf, size_t size, size_t *len) {
    ext_vol *v = vol->priv;
    const char *suf;
    size_t slen;
    int rc = xa_map_name(name, &suf, &slen);
    if (rc) return rc == -EINVAL ? -ENOATTR : rc;
    struct ext4_inode_ref ref;
    rc = get_ref(v, ino, &ref);
    if (rc) return rc;
    xa_set s;
    rc = xa_load(v, &ref, &s);
    if (rc) { put_ref(&ref); return rc; }
    int i = xa_find(&s, suf, slen);
    if (i < 0) rc = -ENOATTR;
    else {
        xa_ent *x = &s.e[i];
        *len = x->vlen;
        if (buf) {
            if (size < x->vlen) rc = -ERANGE;
            else if (x->vinum) rc = ea_inode_read(v, x->vinum, buf, x->vlen);
            else if (x->vlen) memcpy(buf, x->val, x->vlen);
        }
    }
    xa_free(&s);
    put_ref(&ref);
    return rc;
}

/* Names listed without "user.": the reverse-DNS names macOS uses (com.apple.FinderInfo,
 * org.*, net.*), which is how they were stored. Other user.* names keep the prefix. */
static int xa_list_strip(const xa_ent *x) {
    return (x->nlen > 4 && (!memcmp(x->name, "com.", 4) || !memcmp(x->name, "org.", 4) ||
                            !memcmp(x->name, "net.", 4)));
}

static int ext_listxattr(cmfs_volume *vol, cmfs_ino ino, char *buf, size_t size, size_t *len) {
    ext_vol *v = vol->priv;
    struct ext4_inode_ref ref;
    int rc = get_ref(v, ino, &ref);
    if (rc) return rc;
    xa_set s;
    rc = xa_load(v, &ref, &s);
    put_ref(&ref);
    if (rc) return rc;
    size_t need = 0;
    for (int i = 0; i < s.n; i++) {
        if (s.e[i].idx != XA_INDEX_USER) continue;
        need += (xa_list_strip(&s.e[i]) ? 0 : 5) + s.e[i].nlen + 1;
    }
    *len = need;
    if (buf) {
        if (size < need) rc = -ERANGE;
        else {
            size_t o = 0;
            for (int i = 0; i < s.n; i++) {
                if (s.e[i].idx != XA_INDEX_USER) continue;
                if (!xa_list_strip(&s.e[i])) { memcpy(buf + o, "user.", 5); o += 5; }
                memcpy(buf + o, s.e[i].name, s.e[i].nlen);
                o += s.e[i].nlen;
                buf[o++] = 0;
            }
        }
    }
    xa_free(&s);
    return rc;
}

static int writable_inode(struct ext4_inode *in) {
    return (i_flags(in) & (IF_IMMUTABLE | IF_APPEND)) ? -EPERM : 0;
}

static int ext_setxattr(cmfs_volume *vol, cmfs_ino ino, const char *name, const void *value, size_t size,
                        int flags) {
    ext_vol *v = vol->priv;
    const char *suf;
    size_t slen;
    int rc = xa_map_name(name, &suf, &slen);
    if (rc) return rc;
    if (size > XA_MAX_VALUE) return -E2BIG;
    struct ext4_inode_ref ref;
    rc = get_ref(v, ino, &ref);
    if (rc) return rc;
    if ((rc = writable_inode(ref.inode))) { put_ref(&ref); return rc; }
    uint8_t *ib;
    uint32_t isz = 0;
    int have_ibody = ibody_room(v, ref.inode, &ib, &isz);
    size_t ent = XA_LEN(slen) + XA_VSIZE(size);
    if (ent + 4 > v->bs - XA_BLOCK_HDR && (!have_ibody || ent + 8 > isz)) { put_ref(&ref); return -E2BIG; }

    xa_set s;
    rc = xa_load(v, &ref, &s);
    if (rc) { put_ref(&ref); return note(v, rc); }
    int i = xa_find(&s, suf, slen);
    if (i >= 0 && (flags & CMFS_XATTR_CREATE)) { rc = -EEXIST; goto out; }
    if (i < 0 && (flags & CMFS_XATTR_REPLACE)) { rc = -ENOATTR; goto out; }
    int block_changed = 0;
    if (i >= 0) {
        if (s.e[i].in_block) block_changed = 1;
        free(s.e[i].val);
        s.e[i] = s.e[--s.n];
    }
    xa_ent x;
    memset(&x, 0, sizeof x);
    x.idx = XA_INDEX_USER;
    x.nlen = (uint8_t)slen;
    memcpy(x.name, suf, slen);
    x.vlen = (uint32_t)size;
    if (size) {
        x.val = malloc(size);
        if (!x.val) { rc = -ENOMEM; goto out; }
        memcpy(x.val, value, size);
    }
    x.in_block = 0;
    if ((rc = xa_push(&s, &x))) { free(x.val); goto out; }
    /* In the inode if it fits (+4 for the magic), else in the block. */
    if (!have_ibody || xa_need(&s, 0) + 4 > isz) {
        s.e[s.n - 1].in_block = 1;
        block_changed = 1;
        if (xa_need(&s, 1) > v->bs - XA_BLOCK_HDR) { rc = -ENOSPC; goto out; }
    }
    if (!ext4_sb_feature_com(&v->fs->sb, EXT4_FCOM_EXT_ATTR)) {
        /* Like Linux: the first xattr turns the ext_attr feature on. */
        if (to_le32(v->fs->sb.rev_level) == 0) { rc = -ENOTSUP; goto out; }
        ext4_set32(&v->fs->sb, features_compatible,
                   ext4_get32(&v->fs->sb, features_compatible) | EXT4_FCOM_EXT_ATTR);
    }
    rc = xa_commit(v, &ref, &s, block_changed);
    if (!rc) touch(v, &ref, 0);
    else note(v, rc);
out:
    xa_free(&s);
    int prc = put_ref(&ref);
    return rc ? rc : note(v, prc);
}

static int ext_removexattr(cmfs_volume *vol, cmfs_ino ino, const char *name) {
    ext_vol *v = vol->priv;
    const char *suf;
    size_t slen;
    int rc = xa_map_name(name, &suf, &slen);
    if (rc) return rc == -EINVAL ? -ENOATTR : rc;
    struct ext4_inode_ref ref;
    rc = get_ref(v, ino, &ref);
    if (rc) return rc;
    if ((rc = writable_inode(ref.inode))) { put_ref(&ref); return rc; }
    xa_set s;
    rc = xa_load(v, &ref, &s);
    if (rc) { put_ref(&ref); return note(v, rc); }
    int i = xa_find(&s, suf, slen);
    if (i < 0) rc = -ENOATTR;
    else {
        int block_changed = s.e[i].in_block;
        free(s.e[i].val);
        s.e[i] = s.e[--s.n];
        rc = xa_commit(v, &ref, &s, block_changed);
        if (!rc) touch(v, &ref, 0);
        else note(v, rc);
    }
    xa_free(&s);
    int prc = put_ref(&ref);
    return rc ? rc : note(v, prc);
}

/* ---------------------------------------------------------------------------------------
 * Namespace
 * ------------------------------------------------------------------------------------- */

/* Linux's rule: no extents, target in i_block, no data blocks besides an xattr block. */
static int fast_symlink(ext_vol *v, struct ext4_inode *in) {
    if (i_flags(in) & (IF_EXTENTS | IF_INLINE_DATA)) return 0;
    uint64_t blocks = ext4_inode_get_blocks_count(&v->fs->sb, in);
    if (ext4_inode_get_file_acl(in, &v->fs->sb)) {
        uint64_t xb = v->bs / 512;
        blocks = blocks > xb ? blocks - xb : 0;
    }
    return blocks == 0 && i_size(v, in) < sizeof in->blocks;
}

/* Frees an inode whose last link is gone: xattr block, data, then the inode. */
static int free_inode(ext_vol *v, uint32_t ino) {
    struct ext4_inode_ref ref;
    int r = ext4_fs_get_inode_ref(v->fs, ino, &ref);
    if (r) return lw(r);
    /* The xattr block first, so i_blocks no longer counts it (lwext4 tells fast from
     * slow symlinks by i_blocks). */
    int rc = xa_release_block(v, &ref);
    ext4_inode_set_links_cnt(ref.inode, 0);
    ref.dirty = true;
    int prc = put_ref(&ref);
    if (rc) return rc;
    if (prc) return prc;
    r = ext4_fs_get_inode_ref(v->fs, ino, &ref);
    if (r) return lw(r);
    uint32_t fmt = i_mode(ref.inode) & S_IFMT_;
    int has_data = fmt == S_IFREG_ || fmt == S_IFDIR_ || (fmt == S_IFLNK_ && !fast_symlink(v, ref.inode));
    if (!has_data) {
        /* Fast symlink target or device number: not block pointers. */
        memset(ref.inode->blocks, 0, sizeof ref.inode->blocks);
        ext4_inode_set_size(ref.inode, 0);
        ref.dirty = true;
    }
    prc = put_ref(&ref);
    if (prc) return prc;
    if (has_data) {
        r = ext4_cm_truncate(v->mp, ino, 0);
        if (r) return lw(r);
    }
    r = ext4_fs_get_inode_ref(v->fs, ino, &ref);
    if (r) return lw(r);
    struct timespec now;
    now_ts(&now);
    ext4_inode_set_del_time(ref.inode, (uint32_t)now.tv_sec);
    r = ext4_fs_free_inode(&ref);
    ref.dirty = true;
    prc = put_ref(&ref);
    return r ? lw(r) : prc;
}

static int name_ok(size_t len) {
    if (len == 0) return -EINVAL;
    if (len > 255) return -ENAMETOOLONG;
    return 0;
}

/* NUL-terminated copy: lwext4's error paths call strlen() on names. */
typedef struct { char s[256]; } name_buf;
static const char *cname(name_buf *b, const char *name, size_t len) {
    memcpy(b->s, name, len);
    b->s[len] = 0;
    return b->s;
}

static int dir_for_change(ext_vol *v, cmfs_ino dir, struct ext4_inode_ref *d) {
    int rc = get_ref(v, dir, d);
    if (rc) return rc;
    if (!is_dir(d->inode)) { put_ref(d); return -ENOTDIR; }
    if (i_flags(d->inode) & (IF_IMMUTABLE | IF_ENCRYPT | IF_CASEFOLD | IF_INLINE_DATA)) {
        put_ref(d);
        return (i_flags(d->inode) & IF_IMMUTABLE) ? -EPERM : -ENOTSUP;
    }
    return 0;
}

static int new_node(ext_vol *v, cmfs_ino dir, const char *name, size_t len, uint32_t ifmt, uint32_t perm,
                    const char *target, size_t tlen, cmfs_attr *out) {
    int rc = name_ok(len);
    if (rc) return rc;
    struct ext4_inode_ref d, c;
    rc = dir_for_change(v, dir, &d);
    if (rc) return rc;
    uint32_t ex = 0;
    rc = dir_find(v, &d, name, len, &ex, NULL);
    if (rc == 0) { put_ref(&d); return -EEXIST; }
    if (rc != -ENOENT) { put_ref(&d); return rc; }
    if (ifmt == S_IFDIR_ && !ext4_sb_feature_ro_com(&v->fs->sb, R_DIR_NLINK) &&
        ext4_inode_get_links_cnt(d.inode) >= MAX_LINKS) {
        put_ref(&d);
        return -EMLINK;
    }
    int ftype = ifmt == S_IFDIR_ ? EXT4_DE_DIR : ifmt == S_IFLNK_ ? EXT4_DE_SYMLINK : EXT4_DE_REG_FILE;
    int r = ext4_fs_alloc_inode(v->fs, &c, ftype);
    if (r) { put_ref(&d); return note(v, lw(r)); }

    struct ext4_inode *in = c.inode;
    uint32_t mode = ifmt | (perm & 07777);
    if (ifmt == S_IFDIR_ && (i_mode(d.inode) & S_ISGID_)) mode |= S_ISGID_;
    if (ifmt == S_IFLNK_) mode = S_IFLNK_ | 0777;
    in->mode = to_le16((uint16_t)mode);
    set_uid(in, i_uid(d.inode));
    set_gid(in, i_gid(d.inode));
    ext4_inode_set_generation(in, arc4random());
    if (v->inode_size > 128 && to_le16(in->extra_isize) == 0) {
        uint16_t want = v->inode_size >= 160 ? 32 : (uint16_t)(v->inode_size - 128);
        in->extra_isize = to_le16(want);
    }
    struct timespec now;
    now_ts(&now);
    set_time(v, in, T_ATIME, &now);
    set_time(v, in, T_MTIME, &now);
    set_time(v, in, T_CTIME, &now);
    set_time(v, in, T_CRTIME, &now);
    int slow_link = 0;
    if (ifmt == S_IFLNK_) {
        if (tlen < sizeof in->blocks) {
            memset(in->blocks, 0, sizeof in->blocks);
            memcpy(in->blocks, target, tlen);
            ext4_inode_set_size(in, tlen);
        } else {
            slow_link = 1;
            if (ext4_sb_feature_incom(&v->fs->sb, I_EXTENTS)) {
                ext4_inode_set_flag(in, IF_EXTENTS);
                ext4_extent_tree_init(&c);
            }
        }
    } else {
        ext4_fs_inode_blocks_init(v->fs, &c);
    }
    c.dirty = true;

    name_buf nb;
    r = ext4_cm_link(v->mp, &d, &c, cname(&nb, name, len), (uint32_t)len, false);
    if (r) {
        /* Not linked: give the inode back. */
        ext4_inode_set_links_cnt(c.inode, 0);
        ext4_fs_free_inode(&c);
        c.dirty = true;
        put_ref(&c);
        put_ref(&d);
        return note(v, lw(r));
    }
    touch(v, &d, 1);
    uint32_t ino = c.index;
    int prc = put_ref(&c);
    int prc2 = put_ref(&d);
    if (prc || prc2) return note(v, prc ? prc : prc2);
    if (slow_link) {
        r = ext4_fs_get_inode_ref(v->fs, ino, &c);
        if (r) return note(v, lw(r));
        size_t done = 0;
        rc = data_write(v, &c, 0, target, tlen, &done);
        prc = put_ref(&c);
        if (rc || prc) return note(v, rc ? rc : prc);
    }
    return attr_of(v, ino, out);
}

static int ext_create(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen, uint32_t mode, cmfs_attr *out) {
    return new_node(vol->priv, dir, name, namelen, S_IFREG_, mode, NULL, 0, out);
}

static int ext_mkdir(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen, uint32_t mode, cmfs_attr *out) {
    return new_node(vol->priv, dir, name, namelen, S_IFDIR_, mode, NULL, 0, out);
}

static int ext_symlink(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen, const char *target,
                       size_t targetlen, cmfs_attr *out) {
    ext_vol *v = vol->priv;
    if (targetlen == 0) return -EINVAL;
    if (targetlen >= v->bs) return -ENAMETOOLONG;
    return new_node(v, dir, name, namelen, S_IFLNK_, 0777, target, targetlen, out);
}

static int ext_link(cmfs_volume *vol, cmfs_ino ino, cmfs_ino dir, const char *name, size_t namelen, cmfs_attr *out) {
    ext_vol *v = vol->priv;
    int rc = name_ok(namelen);
    if (rc) return rc;
    struct ext4_inode_ref d, c;
    rc = dir_for_change(v, dir, &d);
    if (rc) return rc;
    if (dir == ino) { put_ref(&d); return -EPERM; }
    rc = get_ref(v, ino, &c);
    if (rc) { put_ref(&d); return rc; }
    if (is_dir(c.inode)) rc = -EPERM;
    else if (writable_inode(c.inode)) rc = -EPERM;
    else if (ext4_inode_get_links_cnt(c.inode) >= MAX_LINKS) rc = -EMLINK;
    else {
        uint32_t ex;
        rc = dir_find(v, &d, name, namelen, &ex, NULL);
        if (rc == 0) rc = -EEXIST;
        else if (rc == -ENOENT) {
            name_buf nb;
            rc = note(v, lw(ext4_cm_link(v->mp, &d, &c, cname(&nb, name, namelen), (uint32_t)namelen, false)));
            if (!rc) {
                touch(v, &c, 0);
                touch(v, &d, 1);
            }
        }
    }
    int p1 = put_ref(&c), p2 = put_ref(&d);
    if (!rc && (p1 || p2)) rc = note(v, p1 ? p1 : p2);
    if (rc) return rc;
    return attr_of(v, (uint32_t)ino, out);
}

static int ext_unlink(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen) {
    ext_vol *v = vol->priv;
    if (namelen > 255) return -ENOENT;
    struct ext4_inode_ref d, c;
    int rc = dir_for_change(v, dir, &d);
    if (rc) return rc;
    if (i_flags(d.inode) & IF_APPEND) { put_ref(&d); return -EPERM; }
    uint32_t ino;
    rc = dir_find(v, &d, name, namelen, &ino, NULL);
    if (rc) { put_ref(&d); return rc; }
    rc = get_ref(v, ino, &c);
    if (rc) { put_ref(&d); return rc == -ENOENT ? -EIO : rc; }
    if (is_dir(c.inode)) rc = -EPERM;
    else if (writable_inode(c.inode)) rc = -EPERM;
    int last = 0;
    if (!rc) {
        name_buf nb;
        rc = note(v, lw(ext4_cm_unlink(v->mp, &d, &c, cname(&nb, name, namelen), (uint32_t)namelen)));
        if (!rc) {
            touch(v, &d, 1);
            touch(v, &c, 0);
            last = ext4_inode_get_links_cnt(c.inode) == 0;
        }
    }
    int p1 = put_ref(&c), p2 = put_ref(&d);
    if (!rc && (p1 || p2)) rc = note(v, p1 ? p1 : p2);
    if (!rc && last) rc = note(v, free_inode(v, ino));
    return rc;
}

static int ext_rmdir(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen) {
    ext_vol *v = vol->priv;
    if (namelen > 255) return -ENOENT;
    struct ext4_inode_ref d, c;
    int rc = dir_for_change(v, dir, &d);
    if (rc) return rc;
    if (i_flags(d.inode) & IF_APPEND) { put_ref(&d); return -EPERM; }
    uint32_t ino;
    rc = dir_find(v, &d, name, namelen, &ino, NULL);
    if (rc) { put_ref(&d); return rc; }
    rc = get_ref(v, ino, &c);
    if (rc) { put_ref(&d); return rc == -ENOENT ? -EIO : rc; }
    bool has = false;
    if (!is_dir(c.inode)) rc = -ENOTDIR;
    else if (ino == EXT4_INODE_ROOT_INDEX) rc = -EBUSY;
    else if (writable_inode(c.inode)) rc = -EPERM;
    else if ((rc = lw(ext4_cm_has_children(&has, &c))) == 0 && has) rc = -ENOTEMPTY;
    if (!rc) {
        name_buf nb;
        rc = note(v, lw(ext4_cm_unlink(v->mp, &d, &c, cname(&nb, name, namelen), (uint32_t)namelen)));
        if (!rc) {
            touch(v, &d, 1);
            ext4_inode_set_links_cnt(c.inode, 0);
            c.dirty = true;
        }
    }
    int p1 = put_ref(&c), p2 = put_ref(&d);
    if (!rc && (p1 || p2)) rc = note(v, p1 ? p1 : p2);
    if (!rc) rc = note(v, free_inode(v, ino));
    return rc;
}

/* Is `anc` an ancestor of (or equal to) `dir`? Walks ".." up to the root. */
static int is_ancestor(ext_vol *v, uint32_t anc, uint32_t dir) {
    uint32_t cur = dir;
    for (int depth = 0; depth < 65536; depth++) {
        if (cur == anc) return 1;
        if (cur == EXT4_INODE_ROOT_INDEX) return 0;
        uint32_t up;
        int rc = dir_parent(v, cur, &up);
        if (rc) return rc;
        if (up == cur) return 0;
        cur = up;
    }
    return -EIO;
}

static int ext_rename(cmfs_volume *vol, cmfs_ino srcdir, const char *srcname, size_t srclen, cmfs_ino dstdir,
                      const char *dstname, size_t dstlen) {
    ext_vol *v = vol->priv;
    if (srclen > 255) return -ENOENT;
    int rc = name_ok(dstlen);
    if (rc) return rc;
    if (srcdir == dstdir && srclen == dstlen && !memcmp(srcname, dstname, srclen)) {
        struct ext4_inode_ref d;
        uint32_t ino;
        rc = get_ref(v, srcdir, &d);
        if (rc) return rc;
        rc = is_dir(d.inode) ? dir_find(v, &d, srcname, srclen, &ino, NULL) : -ENOTDIR;
        put_ref(&d);
        return rc;
    }

    struct ext4_inode_ref sd, dd, s;
    struct ext4_inode_ref *ddp = &dd;
    rc = dir_for_change(v, srcdir, &sd);
    if (rc) return rc;
    if (dstdir == srcdir) ddp = &sd;
    else if ((rc = dir_for_change(v, dstdir, &dd))) { put_ref(&sd); return rc; }
    int have_s = 0;
    uint32_t sino = 0, dino = 0;
    rc = dir_find(v, &sd, srcname, srclen, &sino, NULL);
    if (rc) goto out;
    if ((i_flags(sd.inode) & IF_APPEND) || (i_flags(ddp->inode) & IF_APPEND)) { rc = -EPERM; goto out; }
    rc = get_ref(v, sino, &s);
    if (rc) { rc = rc == -ENOENT ? -EIO : rc; goto out; }
    have_s = 1;
    if (writable_inode(s.inode)) { rc = -EPERM; goto out; }
    int sdir = is_dir(s.inode);
    rc = dir_find(v, ddp, dstname, dstlen, &dino, NULL);
    if (rc && rc != -ENOENT) goto out;
    rc = 0;
    if (dino == sino) goto out; /* both names already link the same inode */
    if (sdir) {
        if (sino == dstdir) { rc = -EINVAL; goto out; }
        if (dstdir != srcdir) {
            int a = is_ancestor(v, sino, (uint32_t)dstdir);
            if (a < 0) { rc = a; goto out; }
            if (a) { rc = -EINVAL; goto out; }
            if (!ext4_sb_feature_ro_com(&v->fs->sb, R_DIR_NLINK) &&
                ext4_inode_get_links_cnt(ddp->inode) >= MAX_LINKS) { rc = -EMLINK; goto out; }
        }
    }
    name_buf nb;
    if (dino) {
        struct ext4_inode_ref t;
        rc = get_ref(v, dino, &t);
        if (rc) { rc = rc == -ENOENT ? -EIO : rc; goto out; }
        int tdir = is_dir(t.inode);
        bool has = false;
        if (sdir && !tdir) rc = -ENOTDIR;
        else if (!sdir && tdir) rc = -EISDIR;
        else if (writable_inode(t.inode)) rc = -EPERM;
        else if (tdir && (rc = lw(ext4_cm_has_children(&has, &t))) == 0 && has) rc = -ENOTEMPTY;
        int last = 0;
        if (!rc) {
            rc = note(v, lw(ext4_cm_unlink(v->mp, ddp, &t, cname(&nb, dstname, dstlen), (uint32_t)dstlen)));
            if (!rc) {
                if (tdir) ext4_inode_set_links_cnt(t.inode, 0);
                touch(v, &t, 0);
                last = ext4_inode_get_links_cnt(t.inode) == 0;
            }
        }
        int prc = put_ref(&t);
        if (!rc && prc) rc = note(v, prc);
        if (!rc && last) rc = note(v, free_inode(v, dino));
        if (rc) goto out;
    }
    rc = note(v, lw(ext4_cm_link(v->mp, ddp, &s, cname(&nb, dstname, dstlen), (uint32_t)dstlen, true)));
    if (rc) goto out;
    rc = note(v, lw(ext4_dir_remove_entry(&sd, srcname, (uint32_t)srclen)));
    if (rc) goto out;
    if (sdir) {
        ext4_fs_inode_links_count_dec(&sd);
        sd.dirty = true;
    }
    touch(v, &s, 0);
    touch(v, &sd, 1);
    if (ddp != &sd) touch(v, ddp, 1);
out:
    {
        int p = 0;
        if (have_s) p = put_ref(&s);
        if (ddp != &sd) { int p2 = put_ref(ddp); if (!p) p = p2; }
        int p3 = put_ref(&sd);
        if (!p) p = p3;
        if (!rc && p) rc = note(v, p);
    }
    return rc;
}

static int ext_readlink(cmfs_volume *vol, cmfs_ino ino, char *buf, size_t size, size_t *len) {
    ext_vol *v = vol->priv;
    struct ext4_inode_ref ref;
    int rc = get_ref(v, ino, &ref);
    if (rc) return rc;
    *len = 0;
    if (!is_lnk(ref.inode)) { put_ref(&ref); return -EINVAL; }
    struct ext4_inode *in = ref.inode;
    uint64_t sz = i_size(v, in);
    if (sz > 65536) { put_ref(&ref); return -EIO; }
    size_t n = sz < size ? (size_t)sz : size;
    if (i_flags(in) & IF_INLINE_DATA) rc = -ENOTSUP;
    else if (i_flags(in) & IF_ENCRYPT) rc = -EACCES;
    else if (fast_symlink(v, in)) {
        memcpy(buf, in->blocks, n);
        *len = n;
    } else {
        size_t done = 0;
        rc = data_read(v, &ref, 0, buf, n, &done);
        if (!rc) *len = done;
    }
    put_ref(&ref);
    return rc;
}

static int ext_read(cmfs_volume *vol, cmfs_ino ino, uint64_t offset, void *buf, size_t len, size_t *done) {
    ext_vol *v = vol->priv;
    struct ext4_inode_ref ref;
    int rc = get_ref(v, ino, &ref);
    if (rc) return rc;
    if (is_dir(ref.inode)) rc = -EISDIR;
    else if (!is_reg(ref.inode)) rc = -EINVAL;
    else if (i_flags(ref.inode) & IF_ENCRYPT) rc = -EACCES;
    else if (i_flags(ref.inode) & IF_INLINE_DATA) rc = -ENOTSUP;
    else rc = data_read(v, &ref, offset, buf, len, done);
    put_ref(&ref);
    return rc;
}

static int ext_write(cmfs_volume *vol, cmfs_ino ino, uint64_t offset, const void *buf, size_t len, size_t *done) {
    ext_vol *v = vol->priv;
    struct ext4_inode_ref ref;
    int rc = get_ref(v, ino, &ref);
    if (rc) return rc;
    uint32_t f = i_flags(ref.inode);
    if (is_dir(ref.inode)) rc = -EISDIR;
    else if (!is_reg(ref.inode)) rc = -EINVAL;
    else if (f & IF_IMMUTABLE) rc = -EPERM;
    else if ((f & IF_APPEND) && offset != i_size(v, ref.inode)) rc = -EPERM;
    else if (f & (IF_ENCRYPT | IF_INLINE_DATA | IF_VERITY)) rc = -ENOTSUP;
    else if (len && offset + len > max_file_size(v, uses_extents(v, ref.inode))) rc = -EFBIG;
    if (!rc && len) {
        rc = data_write(v, &ref, offset, buf, len, done);
        touch(v, &ref, 1);
        if (rc) note(v, rc);
    }
    int prc = put_ref(&ref);
    return rc ? rc : note(v, prc);
}

static int ext_truncate(cmfs_volume *vol, cmfs_ino ino, uint64_t size) {
    ext_vol *v = vol->priv;
    struct ext4_inode_ref ref;
    int rc = get_ref(v, ino, &ref);
    if (rc) return rc;
    uint32_t f = i_flags(ref.inode);
    if (is_dir(ref.inode)) rc = -EISDIR;
    else if (!is_reg(ref.inode)) rc = -EINVAL;
    else if (f & (IF_IMMUTABLE | IF_APPEND)) rc = -EPERM;
    else if (f & (IF_ENCRYPT | IF_INLINE_DATA | IF_VERITY)) rc = -ENOTSUP;
    else if (size > max_file_size(v, uses_extents(v, ref.inode))) rc = -EFBIG;
    if (rc) { put_ref(&ref); return rc; }
    uint64_t old = i_size(v, ref.inode);
    if (size < old) {
        rc = put_ref(&ref);
        if (rc) return note(v, rc);
        rc = lw(ext4_cm_truncate(v->mp, (uint32_t)ino, size));
        if (rc) return note(v, rc);
        int r = ext4_fs_get_inode_ref(v->fs, (uint32_t)ino, &ref);
        if (r) return note(v, lw(r));
        rc = zero_tail(v, &ref, size);
    } else if (size > old) {
        rc = zero_tail(v, &ref, old);
        if (!rc) rc = set_size(v, &ref, size);
    }
    touch(v, &ref, 1);
    int prc = put_ref(&ref);
    return note(v, rc ? rc : prc);
}

static int ext_setattr(cmfs_volume *vol, cmfs_ino ino, uint32_t mask, const cmfs_attr *in, cmfs_attr *out) {
    ext_vol *v = vol->priv;
    struct ext4_inode_ref ref;
    int rc = get_ref(v, ino, &ref);
    if (rc) return rc;
    struct ext4_inode *i = ref.inode;
    if ((i_flags(i) & IF_IMMUTABLE) && (mask & ~(uint32_t)CMFS_SET_FLAGS)) { put_ref(&ref); return -EPERM; }
    if (mask & CMFS_SET_MODE) i->mode = to_le16((uint16_t)((i_mode(i) & S_IFMT_) | (in->mode & 07777)));
    if (mask & CMFS_SET_UID) set_uid(i, in->uid);
    if (mask & CMFS_SET_GID) set_gid(i, in->gid);
    if (mask & CMFS_SET_ATIME) set_time(v, i, T_ATIME, &in->atime);
    if (mask & CMFS_SET_MTIME) set_time(v, i, T_MTIME, &in->mtime);
    if (mask & CMFS_SET_BTIME) set_time(v, i, T_CRTIME, &in->btime);
    if (mask & CMFS_SET_FLAGS) {
        uint32_t f = i_flags(i) & ~(uint32_t)(IF_IMMUTABLE | IF_APPEND | IF_NODUMP);
        if (in->flags & CMFS_FLAG_IMMUTABLE) f |= IF_IMMUTABLE;
        if (in->flags & CMFS_FLAG_APPEND) f |= IF_APPEND;
        if (in->flags & CMFS_FLAG_NODUMP) f |= IF_NODUMP;
        i->flags = to_le32(f);
    }
    if (mask & CMFS_SET_CTIME) {
        set_time(v, i, T_CTIME, &in->ctime);
    } else {
        struct timespec now;
        now_ts(&now);
        set_time(v, i, T_CTIME, &now);
    }
    ref.dirty = true;
    fill_attr(v, &ref, out);
    return note(v, put_ref(&ref));
}

/* ---------------------------------------------------------------------------------------
 * Health check (read-only)
 * ------------------------------------------------------------------------------------- */

typedef struct ino_set {
    uint32_t *slot;
    size_t cap, n;
} ino_set;

/* Returns 1 if newly added, 0 if present, negative on allocation failure. */
static int iset_add(ino_set *s, uint32_t ino) {
    if ((s->n + 1) * 2 > s->cap) {
        size_t ncap = s->cap ? s->cap * 2 : 1024;
        uint32_t *ns = calloc(ncap, sizeof *ns);
        if (!ns) return -ENOMEM;
        for (size_t i = 0; i < s->cap; i++) {
            if (!s->slot[i]) continue;
            size_t h = (s->slot[i] * 2654435761u) & (ncap - 1);
            while (ns[h]) h = (h + 1) & (ncap - 1);
            ns[h] = s->slot[i];
        }
        free(s->slot);
        s->slot = ns;
        s->cap = ncap;
    }
    size_t h = (ino * 2654435761u) & (s->cap - 1);
    while (s->slot[h]) {
        if (s->slot[h] == ino) return 0;
        h = (h + 1) & (s->cap - 1);
    }
    s->slot[h] = ino;
    s->n++;
    return 1;
}

typedef struct chk {
    ext_vol *v;
    cmfs_report_cb report;
    cmfs_progress_cb progress;
    void *ctx;
    cmfs_check_summary *sum;
    ino_set seen;
    uint32_t *stack;
    size_t sn, scap;
    uint64_t visited, expected;
    uint32_t n_unreadable, n_mismatch;
    int cancelled;
    int oom;
} chk;

#define CHK_MAX_LINES 20

static void chk_unreadable(chk *c, const char *msg) {
    if (++c->n_unreadable <= CHK_MAX_LINES) cmfs_report(c->report, c->ctx, c->sum, CMFS_SEV_PROBLEM, "tree.unreadable", "%s", msg);
    else c->sum->problems++;
}

static int chk_progress(chk *c) {
    if (!c->progress || (c->visited & 255)) return 0;
    uint64_t pm = c->expected ? c->visited * 1000 / c->expected : 0;
    if (pm > 999) pm = 999;
    if (c->progress(c->ctx, (int)pm)) { c->cancelled = 1; return 1; }
    return 0;
}

static int chk_entry(void *ctx, struct ext4_dir_en *de, uint64_t off) {
    (void)off;
    chk *c = ctx;
    ext_vol *v = c->v;
    struct ext4_sblock *sb = &v->fs->sb;
    uint32_t ino = ext4_dir_en_get_inode(de);
    if (!ino) return 0;
    size_t nl = ext4_dir_en_get_name_len(sb, de);
    if (dots(de->name, nl)) return 0;
    c->visited++;
    if (chk_progress(c)) return 1;
    if (ino > ext4_get32(sb, inodes_count)) {
        chk_unreadable(c, "A directory entry points to an inode number outside the file system.");
        return 0;
    }
    struct ext4_inode_ref r;
    if (ext4_fs_get_inode_ref(v->fs, ino, &r) != EOK) {
        chk_unreadable(c, "An inode could not be read from the disk.");
        return 0;
    }
    uint32_t mode = i_mode(r.inode);
    uint32_t t = mode_type(mode);
    uint16_t links = ext4_inode_get_links_cnt(r.inode);
    uint64_t size = i_size(v, r.inode);
    ext4_fs_put_inode_ref(&r);
    if (links == 0 || t == CMFS_T_UNKNOWN) {
        chk_unreadable(c, "A directory entry points to an inode that is not in use.");
        return 0;
    }
    if (ext4_sb_feature_incom(sb, I_FILETYPE)) {
        uint32_t dt = dirent_type(ext4_dir_en_get_inode_type(sb, de));
        if (dt != CMFS_T_UNKNOWN && dt != t) {
            if (++c->n_mismatch <= CHK_MAX_LINES)
                cmfs_report(c->report, c->ctx, c->sum, CMFS_SEV_WARNING, "tree.type-mismatch",
                            "A directory entry records a different item type than its inode.");
            else c->sum->warnings++;
        }
    }
    if (t == CMFS_T_DIR) {
        int added = iset_add(&c->seen, ino);
        if (added < 0) { c->oom = 1; return 1; }
        if (!added) return 0; /* a second link to a directory: not followed */
        c->sum->directories++;
        if (c->sn == c->scap) {
            size_t ncap = c->scap ? c->scap * 2 : 256;
            uint32_t *ns = realloc(c->stack, ncap * sizeof *ns);
            if (!ns) { c->oom = 1; return 1; }
            c->stack = ns;
            c->scap = ncap;
        }
        c->stack[c->sn++] = ino;
    } else {
        if (links > 1) {
            int added = iset_add(&c->seen, ino);
            if (added < 0) { c->oom = 1; return 1; }
            if (!added) return 0;
        }
        if (t == CMFS_T_SYMLINK) c->sum->symlinks++;
        else {
            c->sum->files++;
            if (t == CMFS_T_FILE) c->sum->bytes_in_files += size;
        }
    }
    return 0;
}

static void chk_tree(chk *c) {
    ext_vol *v = c->v;
    struct ext4_sblock *sb = &v->fs->sb;
    c->expected = ext4_get32(sb, inodes_count) - ext4_get32(sb, free_inodes_count);
    iset_add(&c->seen, EXT4_INODE_ROOT_INDEX);
    c->sum->directories = 1;
    c->stack = malloc(256 * sizeof *c->stack);
    if (!c->stack) { c->oom = 1; return; }
    c->scap = 256;
    c->stack[c->sn++] = EXT4_INODE_ROOT_INDEX;
    while (c->sn && !c->cancelled && !c->oom) {
        uint32_t dir = c->stack[--c->sn];
        struct ext4_inode_ref d;
        if (ext4_fs_get_inode_ref(v->fs, dir, &d) != EOK) {
            chk_unreadable(c, "A directory inode could not be read.");
            continue;
        }
        if (!is_dir(d.inode) || (i_flags(d.inode) & (IF_ENCRYPT | IF_INLINE_DATA))) {
            ext4_fs_put_inode_ref(&d);
            continue;
        }
        int rc = dir_walk(v, &d, 0, chk_entry, c);
        ext4_fs_put_inode_ref(&d);
        if (rc < 0) chk_unreadable(c, "A directory could not be read completely.");
    }
}

static uint32_t count_zero_bits(const uint8_t *bm, uint32_t nbits) {
    uint32_t z = 0;
    for (uint32_t i = 0; i < nbits; i++)
        if (!(bm[i >> 3] & (1u << (i & 7)))) z++;
    return z;
}

static void chk_free_counts(chk *c) {
    ext_vol *v = c->v;
    struct ext4_sblock *sb = &v->fs->sb;
    if (ext4_sb_feature_ro_com(sb, R_BIGALLOC)) return;
    uint32_t groups = ext4_block_group_cnt(sb);
    uint32_t bad_b = 0, bad_i = 0;
    int csum_groups = ext4_sb_feature_ro_com(sb, R_GDT_CSUM) || ext4_sb_feature_ro_com(sb, R_METADATA_CSUM);
    for (uint32_t g = 0; g < groups && !c->cancelled; g++) {
        struct ext4_bgroup bg;
        if (read_desc(v, g, &bg)) { chk_unreadable(c, "A block group descriptor could not be read."); continue; }
        uint16_t fl = to_le16(bg.flags);
        struct ext4_block b;
        if (!(csum_groups && (fl & EXT4_BLOCK_GROUP_BLOCK_UNINIT))) {
            uint64_t bb = ext4_bg_get_block_bitmap(&bg, sb);
            if (bb && bb < ext4_sb_get_blocks_cnt(sb) && ext4_trans_block_get(&v->bd, &b, bb) == EOK) {
                uint32_t z = count_zero_bits(b.data, ext4_blocks_in_group_cnt(sb, g));
                ext4_block_set(&v->bd, &b);
                if (z != ext4_bg_get_free_blocks_count(&bg, sb)) bad_b++;
            } else {
                chk_unreadable(c, "A block bitmap could not be read.");
            }
        }
        if (!(csum_groups && (fl & EXT4_BLOCK_GROUP_INODE_UNINIT))) {
            uint64_t ib = ext4_bg_get_inode_bitmap(&bg, sb);
            if (ib && ib < ext4_sb_get_blocks_cnt(sb) && ext4_trans_block_get(&v->bd, &b, ib) == EOK) {
                uint32_t z = count_zero_bits(b.data, ext4_inodes_in_group_cnt(sb, g));
                ext4_block_set(&v->bd, &b);
                if (z != ext4_bg_get_free_inodes_count(&bg, sb)) bad_i++;
            } else {
                chk_unreadable(c, "An inode bitmap could not be read.");
            }
        }
        if (c->progress && (g & 63) == 0 && c->progress(c->ctx, 999)) c->cancelled = 1;
    }
    if (bad_b)
        cmfs_report(c->report, c->ctx, c->sum, CMFS_SEV_WARNING, "ext.free-count",
                    "The free block counts of %u block groups do not match their bitmaps.", bad_b);
    if (bad_i)
        cmfs_report(c->report, c->ctx, c->sum, CMFS_SEV_WARNING, "ext.free-count",
                    "The free inode counts of %u block groups do not match their bitmaps.", bad_i);
}

static int ext_check(const cmfs_device *dev, int quick, cmfs_report_cb report, cmfs_progress_cb progress, void *ctx,
                     cmfs_check_summary *summary) {
    struct ext4_sblock sb;
    int rc = read_sb(dev, &sb);
    if (rc) return rc;
    sb_facts f;
    sb_classify(dev, &sb, &f);
    const char *fmt = cmfs_format_name(sb_format(&sb));
    if (f.insane) {
        cmfs_report(report, ctx, summary, CMFS_SEV_PROBLEM, "ext.superblock",
                    "The %s superblock is damaged (%s).", fmt, f.insane);
        summary->complete = 1;
        return 0;
    }
    if (f.small_device)
        cmfs_report(report, ctx, summary, CMFS_SEV_PROBLEM, "ext.size",
                    "The %s file system is larger than the device that holds it.", fmt);
    if (f.issues & CMFS_ISSUE_JOURNAL_REPLAY)
        cmfs_report(report, ctx, summary, CMFS_SEV_WARNING, "ext.journal-replay",
                    "The journal holds changes that were never written to the file system; Linux or e2fsck must replay it.");
    if (f.issues & CMFS_ISSUE_DIRTY)
        cmfs_report(report, ctx, summary, CMFS_SEV_WARNING, "ext.dirty",
                    "The file system was not unmounted cleanly and should be checked with e2fsck.");
    if (f.issues & CMFS_ISSUE_ERRORS)
        cmfs_report(report, ctx, summary, CMFS_SEV_PROBLEM, "ext.errors",
                    "Linux recorded errors on this file system; it needs a repair with e2fsck.");
    if (f.issues & CMFS_ISSUE_NEEDS_CHECK)
        cmfs_report(report, ctx, summary, CMFS_SEV_INFO, "ext.needs-check",
                    "The mount count or time since the last check calls for a routine e2fsck run.");
    if (f.issues & CMFS_ISSUE_RO_FEATURES) {
        char feats[256];
        feature_names(feats, sizeof feats, f.ro_in, f.ro_ro, f.ro_c);
        cmfs_report(report, ctx, summary, CMFS_SEV_INFO, "ext.ro-features",
                    "This file system uses features Crossmount can read but not write (%s).", feats);
    }
    if (f.unsupported_in) {
        char feats[256];
        feature_names(feats, sizeof feats, f.unsupported_in, 0, 0);
        cmfs_report(report, ctx, summary, CMFS_SEV_PROBLEM, "ext.unsupported",
                    "This file system uses features Crossmount cannot read (%s).", feats);
    }
    if (quick || !f.can_mount) {
        summary->complete = 1;
        return 0;
    }

    ext_vol *v;
    rc = vol_open(dev, 1, &v);
    if (rc) {
        cmfs_report(report, ctx, summary, CMFS_SEV_PROBLEM, "ext.mount",
                    "The file system could not be opened for checking.");
        summary->complete = 0;
        return 0;
    }
    chk c;
    memset(&c, 0, sizeof c);
    c.v = v;
    c.report = report;
    c.progress = progress;
    c.ctx = ctx;
    c.sum = summary;
    if (progress && progress(ctx, 0)) c.cancelled = 1;
    if (!c.cancelled) chk_tree(&c);
    if (!c.cancelled && !c.oom) chk_free_counts(&c);
    if (c.n_unreadable > CHK_MAX_LINES)
        cmfs_report(report, ctx, NULL, CMFS_SEV_PROBLEM, "tree.unreadable",
                    "%u more unreadable entries were found.", c.n_unreadable - CHK_MAX_LINES);
    if (c.n_mismatch > CHK_MAX_LINES)
        cmfs_report(report, ctx, NULL, CMFS_SEV_WARNING, "tree.type-mismatch",
                    "%u more entries with a mismatched type were found.", c.n_mismatch - CHK_MAX_LINES);
    if (c.oom)
        cmfs_report(report, ctx, summary, CMFS_SEV_WARNING, "check.memory",
                    "The check ran out of memory and stopped early.");
    summary->complete = !c.cancelled && !c.oom;
    if (summary->complete && progress) progress(ctx, 1000);
    free(c.seen.slot);
    free(c.stack);
    vol_close(v);
    return 0;
}

/* ---------------------------------------------------------------------------------------
 * Periodic metadata flush
 *
 * Metadata sits in the write-back cache until it is full, a sync, or unmount. After a
 * change, if FLUSH_INTERVAL seconds have passed since the last flush, the cache is
 * written out, so an unplugged disk loses at most a few seconds of metadata (like the
 * Linux journal commit interval). File data is always written straight away.
 * ------------------------------------------------------------------------------------- */

#define FLUSH_INTERVAL 5

static int after_change(cmfs_volume *vol, int rc) {
    ext_vol *v = vol->priv;
    if (v->ro) return rc;
    time_t now = mono_now();
    if (now - v->last_flush >= FLUSH_INTERVAL) {
        v->last_flush = now;
        int frc = lw(ext4_cm_flush(v->mp));
        if (frc && !rc) rc = frc;
    }
    return rc;
}

#define WRAP(name, params, args) \
    static int w_##name params { return after_change(vol, ext_##name args); }
WRAP(create, (cmfs_volume *vol, cmfs_ino d, const char *n, size_t l, uint32_t m, cmfs_attr *o), (vol, d, n, l, m, o))
WRAP(mkdir, (cmfs_volume *vol, cmfs_ino d, const char *n, size_t l, uint32_t m, cmfs_attr *o), (vol, d, n, l, m, o))
WRAP(symlink, (cmfs_volume *vol, cmfs_ino d, const char *n, size_t l, const char *t, size_t tl, cmfs_attr *o),
     (vol, d, n, l, t, tl, o))
WRAP(link, (cmfs_volume *vol, cmfs_ino i, cmfs_ino d, const char *n, size_t l, cmfs_attr *o), (vol, i, d, n, l, o))
WRAP(unlink, (cmfs_volume *vol, cmfs_ino d, const char *n, size_t l), (vol, d, n, l))
WRAP(rmdir, (cmfs_volume *vol, cmfs_ino d, const char *n, size_t l), (vol, d, n, l))
WRAP(rename, (cmfs_volume *vol, cmfs_ino sd, const char *sn, size_t sl, cmfs_ino dd, const char *dn, size_t dl),
     (vol, sd, sn, sl, dd, dn, dl))
WRAP(write, (cmfs_volume *vol, cmfs_ino i, uint64_t o, const void *b, size_t l, size_t *d), (vol, i, o, b, l, d))
WRAP(truncate, (cmfs_volume *vol, cmfs_ino i, uint64_t s), (vol, i, s))
WRAP(setattr, (cmfs_volume *vol, cmfs_ino i, uint32_t m, const cmfs_attr *in, cmfs_attr *o), (vol, i, m, in, o))
WRAP(setxattr, (cmfs_volume *vol, cmfs_ino i, const char *n, const void *val, size_t s, int f), (vol, i, n, val, s, f))
WRAP(removexattr, (cmfs_volume *vol, cmfs_ino i, const char *n), (vol, i, n))
#undef WRAP

/* ---------------------------------------------------------------------------------------
 * Backend table
 * ------------------------------------------------------------------------------------- */

const cmfs_backend cmfs_ext4_backend = {
    .name = "ext4",
    .probe = ext_probe,
    .assess = ext_assess,
    .mount = ext_mount,
    .unmount = ext_unmount,
    .sync = ext_sync,
    .label = ext_label,
    .statfs = ext_statfs,
    .getattr = ext_getattr,
    .lookup = ext_lookup,
    .readdir = ext_readdir,
    .create = w_create,
    .mkdir = w_mkdir,
    .symlink = w_symlink,
    .link = w_link,
    .unlink = w_unlink,
    .rmdir = w_rmdir,
    .rename = w_rename,
    .readlink = ext_readlink,
    .read = ext_read,
    .write = w_write,
    .truncate = w_truncate,
    .setattr = w_setattr,
    .getxattr = ext_getxattr,
    .setxattr = w_setxattr,
    .listxattr = ext_listxattr,
    .removexattr = w_removexattr,
    .close = NULL,
    .forget = NULL,
    .check = ext_check,
};
