/*
 * cmfs.c - common layer: device I/O helpers, format dispatch, per-volume locking.
 *
 * Copyright (c) 2026 Macloving. GPL-2.0-or-later, see FSModule/LICENSE.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cmfs_internal.h"

#define CMFS_VERSION "1.0.0 (ntfs-3g 2026.12.17, lwext4 1.0.0+58bcf89)"

const char *cmfs_version(void) { return CMFS_VERSION; }

/* ---------------------------------------------------------------------------------------
 * Device I/O with read-modify-write for unaligned ranges
 * ------------------------------------------------------------------------------------- */

static int dev_sector(const cmfs_device *dev) {
    return dev->sector_size ? (int)dev->sector_size : 512;
}

int cmfs_dev_pread(const cmfs_device *dev, uint64_t offset, void *buf, size_t len) {
    if (len == 0) return 0;
    if (offset + len > dev->size_bytes || offset + len < offset) return -EIO;
    const uint64_t ss = (uint64_t)dev_sector(dev);
    uint8_t *out = buf;
    /* Fast path: aligned. */
    if (offset % ss == 0 && len % ss == 0) return dev->read(dev->ctx, offset, buf, len);

    uint64_t start = offset - offset % ss;
    uint64_t end = offset + len;
    uint64_t aligned_end = (end + ss - 1) / ss * ss;
    /* Head sector. */
    uint8_t *bounce = malloc(ss);
    if (!bounce) return -ENOMEM;
    int rc = 0;
    uint64_t pos = offset;
    if (start != offset) {
        rc = dev->read(dev->ctx, start, bounce, ss);
        if (rc) goto out;
        size_t take = (size_t)((start + ss) - offset);
        if (take > len) take = len;
        memcpy(out, bounce + (offset - start), take);
        out += take;
        pos += take;
    }
    /* Middle: whole sectors straight into the caller's buffer. */
    uint64_t mid_end = end - end % ss;
    if (pos < mid_end) {
        rc = dev->read(dev->ctx, pos, out, (size_t)(mid_end - pos));
        if (rc) goto out;
        out += mid_end - pos;
        pos = mid_end;
    }
    /* Tail sector. */
    if (pos < end) {
        rc = dev->read(dev->ctx, pos, bounce, ss);
        if (rc) goto out;
        memcpy(out, bounce, (size_t)(end - pos));
    }
    (void)aligned_end;
out:
    free(bounce);
    return rc;
}

int cmfs_dev_pwrite(const cmfs_device *dev, uint64_t offset, const void *buf, size_t len) {
    if (len == 0) return 0;
    if (!dev->writable) return -EROFS;
    if (offset + len > dev->size_bytes || offset + len < offset) return -ENOSPC;
    const uint64_t ss = (uint64_t)dev_sector(dev);
    const uint8_t *in = buf;
    if (offset % ss == 0 && len % ss == 0) return dev->write(dev->ctx, offset, buf, len);

    uint8_t *bounce = malloc(ss);
    if (!bounce) return -ENOMEM;
    int rc = 0;
    uint64_t pos = offset;
    uint64_t end = offset + len;
    uint64_t head = offset - offset % ss;
    if (head != offset) {
        rc = dev->read(dev->ctx, head, bounce, ss);
        if (rc) goto out;
        size_t take = (size_t)((head + ss) - offset);
        if (take > len) take = len;
        memcpy(bounce + (offset - head), in, take);
        rc = dev->write(dev->ctx, head, bounce, ss);
        if (rc) goto out;
        in += take;
        pos += take;
    }
    uint64_t mid_end = end - end % ss;
    if (pos < mid_end) {
        rc = dev->write(dev->ctx, pos, in, (size_t)(mid_end - pos));
        if (rc) goto out;
        in += mid_end - pos;
        pos = mid_end;
    }
    if (pos < end) {
        rc = dev->read(dev->ctx, pos, bounce, ss);
        if (rc) goto out;
        memcpy(bounce, in, (size_t)(end - pos));
        rc = dev->write(dev->ctx, pos, bounce, ss);
    }
out:
    free(bounce);
    return rc;
}

int cmfs_dev_flush(const cmfs_device *dev) {
    if (!dev->flush) return 0;
    return dev->flush(dev->ctx);
}

/* ---------------------------------------------------------------------------------------
 * Messages
 * ------------------------------------------------------------------------------------- */

void cmfs_detail(cmfs_assessment *a, const char *fmt, ...) {
    if (!a) return;
    size_t used = strlen(a->detail);
    if (used >= sizeof(a->detail) - 2) return;
    if (used) { a->detail[used++] = ' '; a->detail[used] = 0; }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(a->detail + used, sizeof(a->detail) - used, fmt, ap);
    va_end(ap);
}

void cmfs_report(cmfs_report_cb cb, void *ctx, cmfs_check_summary *s, int severity, const char *code,
                 const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (s) {
        if (severity == CMFS_SEV_PROBLEM) s->problems++;
        else if (severity == CMFS_SEV_WARNING) s->warnings++;
    }
    if (cb) cb(ctx, severity, code, msg);
}

/* ---------------------------------------------------------------------------------------
 * Probe and dispatch
 * ------------------------------------------------------------------------------------- */

static const cmfs_backend *backends[] = { &cmfs_ntfs_backend, &cmfs_ext4_backend };

const char *cmfs_format_name(cmfs_format f) {
    switch (f) {
    case CMFS_FMT_NTFS: return "NTFS";
    case CMFS_FMT_EXT2: return "ext2";
    case CMFS_FMT_EXT3: return "ext3";
    case CMFS_FMT_EXT4: return "ext4";
    case CMFS_FMT_BITLOCKER: return "BitLocker";
    case CMFS_FMT_LUKS: return "LUKS";
    default: return "unknown";
    }
}

/* BitLocker and LUKS are recognised here so they can be explained, never mounted. */
static int probe_encrypted(const cmfs_device *dev, cmfs_probe_info *info) {
    uint8_t sec[512];
    if (dev->size_bytes < sizeof sec) return -EINVAL;
    if (cmfs_dev_pread(dev, 0, sec, sizeof sec)) return -EIO;
    if (memcmp(sec + 3, "-FVE-FS-", 8) == 0) {
        info->format = CMFS_FMT_BITLOCKER;
        info->size_bytes = dev->size_bytes;
        return 0;
    }
    static const uint8_t luks[6] = { 'L', 'U', 'K', 'S', 0xba, 0xbe };
    if (memcmp(sec, luks, sizeof luks) == 0) {
        info->format = CMFS_FMT_LUKS;
        info->size_bytes = dev->size_bytes;
        /* LUKS1 and LUKS2 both keep a 36-byte text UUID at offset 168. */
        memcpy(info->uuid, sec + 168, 36);
        info->uuid[36] = 0;
        return 0;
    }
    return -EINVAL;
}

int cmfs_probe(const cmfs_device *dev, cmfs_probe_info *info) {
    memset(info, 0, sizeof *info);
    if (probe_encrypted(dev, info) == 0) return 0;
    for (size_t i = 0; i < sizeof backends / sizeof backends[0]; i++) {
        memset(info, 0, sizeof *info);
        if (backends[i]->probe(dev, info) == 0) return 0;
    }
    memset(info, 0, sizeof *info);
    return -EINVAL;
}

static const cmfs_backend *backend_for(const cmfs_device *dev, cmfs_probe_info *info) {
    if (cmfs_probe(dev, info) != 0) return NULL;
    switch (info->format) {
    case CMFS_FMT_NTFS: return &cmfs_ntfs_backend;
    case CMFS_FMT_EXT2:
    case CMFS_FMT_EXT3:
    case CMFS_FMT_EXT4: return &cmfs_ext4_backend;
    default: return NULL;
    }
}

int cmfs_assess(const cmfs_device *dev, cmfs_assessment *out) {
    memset(out, 0, sizeof *out);
    cmfs_probe_info info;
    const cmfs_backend *be = backend_for(dev, &info);
    if (!be) {
        if (info.format == CMFS_FMT_BITLOCKER || info.format == CMFS_FMT_LUKS) {
            out->issues |= CMFS_ISSUE_ENCRYPTED;
            cmfs_detail(out, "%s encrypted volume; Crossmount 1.0 cannot unlock it.", cmfs_format_name(info.format));
            return 0;
        }
        return -EINVAL;
    }
    int rc = be->assess(dev, out);
    if (rc) return rc;
    if (!dev->writable) {
        out->issues |= CMFS_ISSUE_DEVICE_READONLY;
        out->can_write = 0;
        cmfs_detail(out, "The device is write-protected.");
    }
    return 0;
}

int cmfs_mount(const cmfs_device *dev, int flags, cmfs_volume **out, cmfs_assessment *assessment) {
    *out = NULL;
    cmfs_assessment local;
    if (!assessment) assessment = &local;
    int rc = cmfs_assess(dev, assessment);
    if (rc) return rc;
    if (!assessment->can_mount) return (assessment->issues & CMFS_ISSUE_ENCRYPTED) ? -EACCES : -EINVAL;
    if (!(flags & CMFS_MOUNT_RDONLY) && !assessment->can_write) return -EROFS;

    cmfs_probe_info info;
    const cmfs_backend *be = backend_for(dev, &info);
    if (!be) return -EINVAL;

    cmfs_volume *vol = calloc(1, sizeof *vol);
    if (!vol) return -ENOMEM;
    pthread_mutex_init(&vol->lock, NULL);
    vol->dev = dev;
    vol->be = be;
    vol->format = info.format;
    vol->readonly = (flags & CMFS_MOUNT_RDONLY) ? 1 : 0;
    rc = be->mount(vol, flags, assessment);
    if (rc) {
        pthread_mutex_destroy(&vol->lock);
        free(vol);
        return rc;
    }
    *out = vol;
    return 0;
}

int cmfs_unmount(cmfs_volume *vol) {
    if (!vol) return 0;
    pthread_mutex_lock(&vol->lock);
    int rc = vol->be->unmount(vol);
    int frc = cmfs_dev_flush(vol->dev);
    pthread_mutex_unlock(&vol->lock);
    pthread_mutex_destroy(&vol->lock);
    free(vol);
    return rc ? rc : frc;
}

int cmfs_is_readonly(const cmfs_volume *vol) { return vol->readonly; }
cmfs_format cmfs_volume_format(const cmfs_volume *vol) { return vol->format; }
cmfs_ino cmfs_root_ino(const cmfs_volume *vol) { return vol->root; }
int cmfs_case_sensitive(const cmfs_volume *vol) { return vol->case_sensitive; }

#define LOCKED(call)                         \
    do {                                     \
        pthread_mutex_lock(&vol->lock);      \
        int rc_ = (call);                    \
        pthread_mutex_unlock(&vol->lock);    \
        return rc_;                          \
    } while (0)

#define WRITE_GUARD() \
    do { if (vol->readonly) return -EROFS; } while (0)

int cmfs_sync(cmfs_volume *vol) {
    pthread_mutex_lock(&vol->lock);
    int rc = vol->readonly ? 0 : vol->be->sync(vol);
    int frc = vol->readonly ? 0 : cmfs_dev_flush(vol->dev);
    pthread_mutex_unlock(&vol->lock);
    return rc ? rc : frc;
}

int cmfs_volume_label(cmfs_volume *vol, char *buf, size_t size) { LOCKED(vol->be->label(vol, buf, size)); }
int cmfs_statfs_get(cmfs_volume *vol, cmfs_statfs *out) { LOCKED(vol->be->statfs(vol, out)); }
int cmfs_getattr(cmfs_volume *vol, cmfs_ino ino, cmfs_attr *out) { LOCKED(vol->be->getattr(vol, ino, out)); }

static int bad_name(const char *name, size_t len) {
    if (len == 0) return -EINVAL;
    if (len == 1 && name[0] == '.') return -EINVAL;
    if (len == 2 && name[0] == '.' && name[1] == '.') return -EINVAL;
    if (memchr(name, '/', len) || memchr(name, 0, len)) return -EINVAL;
    return 0;
}

int cmfs_lookup(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen, cmfs_attr *out) {
    if (bad_name(name, namelen)) return -ENOENT;
    LOCKED(vol->be->lookup(vol, dir, name, namelen, out));
}

/* A damaged or malicious disk can hold names like "../../x" or "". Handed to macOS as one directory
 * entry, such a name would make a program that copies the folder write somewhere else, so it is
 * left out. The files stay on the disk, and lookups already refuse these names. */
typedef struct name_filter { cmfs_readdir_cb cb; void *ctx; } name_filter;

static int filter_names(void *ctx, const char *name, size_t namelen, cmfs_ino ino, uint32_t type, uint64_t cookie,
                        uint64_t next_cookie) {
    const name_filter *f = ctx;
    if (bad_name(name, namelen)) return 0;
    return f->cb(f->ctx, name, namelen, ino, type, cookie, next_cookie);
}

int cmfs_readdir(cmfs_volume *vol, cmfs_ino dir, uint64_t cookie, cmfs_readdir_cb cb, void *ctx) {
    name_filter f = { cb, ctx };
    LOCKED(vol->be->readdir(vol, dir, cookie, filter_names, &f));
}

int cmfs_create(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen, uint32_t mode, cmfs_attr *out) {
    WRITE_GUARD();
    int bn = bad_name(name, namelen);
    if (bn) return bn;
    LOCKED(vol->be->create(vol, dir, name, namelen, mode & 07777, out));
}

int cmfs_mkdir(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen, uint32_t mode, cmfs_attr *out) {
    WRITE_GUARD();
    int bn = bad_name(name, namelen);
    if (bn) return bn;
    LOCKED(vol->be->mkdir(vol, dir, name, namelen, mode & 07777, out));
}

int cmfs_symlink(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen,
                 const char *target, size_t targetlen, cmfs_attr *out) {
    WRITE_GUARD();
    int bn = bad_name(name, namelen);
    if (bn) return bn;
    if (targetlen == 0 || targetlen > 4095) return -ENAMETOOLONG;
    LOCKED(vol->be->symlink(vol, dir, name, namelen, target, targetlen, out));
}

int cmfs_link(cmfs_volume *vol, cmfs_ino ino, cmfs_ino dir, const char *name, size_t namelen, cmfs_attr *out) {
    WRITE_GUARD();
    int bn = bad_name(name, namelen);
    if (bn) return bn;
    LOCKED(vol->be->link(vol, ino, dir, name, namelen, out));
}

int cmfs_unlink(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen) {
    WRITE_GUARD();
    if (bad_name(name, namelen)) return -ENOENT;
    LOCKED(vol->be->unlink(vol, dir, name, namelen));
}

int cmfs_rmdir(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen) {
    WRITE_GUARD();
    if (bad_name(name, namelen)) return -EINVAL;
    LOCKED(vol->be->rmdir(vol, dir, name, namelen));
}

int cmfs_rename(cmfs_volume *vol, cmfs_ino srcdir, const char *srcname, size_t srclen,
                cmfs_ino dstdir, const char *dstname, size_t dstlen) {
    WRITE_GUARD();
    if (bad_name(srcname, srclen)) return -ENOENT;
    int bn = bad_name(dstname, dstlen);
    if (bn) return bn;
    LOCKED(vol->be->rename(vol, srcdir, srcname, srclen, dstdir, dstname, dstlen));
}

int cmfs_readlink(cmfs_volume *vol, cmfs_ino ino, char *buf, size_t size, size_t *len) {
    LOCKED(vol->be->readlink(vol, ino, buf, size, len));
}

int cmfs_read(cmfs_volume *vol, cmfs_ino ino, uint64_t offset, void *buf, size_t len, size_t *done) {
    *done = 0;
    LOCKED(vol->be->read(vol, ino, offset, buf, len, done));
}

int cmfs_write(cmfs_volume *vol, cmfs_ino ino, uint64_t offset, const void *buf, size_t len, size_t *done) {
    *done = 0;
    WRITE_GUARD();
    LOCKED(vol->be->write(vol, ino, offset, buf, len, done));
}

int cmfs_truncate(cmfs_volume *vol, cmfs_ino ino, uint64_t size) {
    WRITE_GUARD();
    LOCKED(vol->be->truncate(vol, ino, size));
}

int cmfs_setattr(cmfs_volume *vol, cmfs_ino ino, uint32_t mask, const cmfs_attr *in, cmfs_attr *out) {
    if (mask == 0) return cmfs_getattr(vol, ino, out);
    WRITE_GUARD();
    LOCKED(vol->be->setattr(vol, ino, mask, in, out));
}

int cmfs_getxattr(cmfs_volume *vol, cmfs_ino ino, const char *name, void *buf, size_t size, size_t *len) {
    *len = 0;
    LOCKED(vol->be->getxattr(vol, ino, name, buf, size, len));
}

int cmfs_setxattr(cmfs_volume *vol, cmfs_ino ino, const char *name, const void *value, size_t size, int flags) {
    WRITE_GUARD();
    LOCKED(vol->be->setxattr(vol, ino, name, value, size, flags));
}

int cmfs_listxattr(cmfs_volume *vol, cmfs_ino ino, char *buf, size_t size, size_t *len) {
    *len = 0;
    LOCKED(vol->be->listxattr(vol, ino, buf, size, len));
}

int cmfs_removexattr(cmfs_volume *vol, cmfs_ino ino, const char *name) {
    WRITE_GUARD();
    LOCKED(vol->be->removexattr(vol, ino, name));
}

int cmfs_close(cmfs_volume *vol, cmfs_ino ino) {
    if (!vol->be->close) return 0;
    LOCKED(vol->be->close(vol, ino));
}

int cmfs_forget(cmfs_volume *vol, cmfs_ino ino) {
    if (!vol->be->forget) return 0;
    LOCKED(vol->be->forget(vol, ino));
}

int cmfs_check(const cmfs_device *dev, int quick, cmfs_report_cb report, cmfs_progress_cb progress,
               void *ctx, cmfs_check_summary *summary) {
    cmfs_check_summary local;
    if (!summary) summary = &local;
    memset(summary, 0, sizeof *summary);
    cmfs_probe_info info;
    const cmfs_backend *be = backend_for(dev, &info);
    if (!be) {
        if (info.format == CMFS_FMT_BITLOCKER || info.format == CMFS_FMT_LUKS) {
            cmfs_report(report, ctx, summary, CMFS_SEV_PROBLEM, "volume.encrypted",
                        "This volume is encrypted with %s, which Crossmount 1.0 cannot unlock.",
                        cmfs_format_name(info.format));
            summary->complete = 1;
            return 0;
        }
        return -EINVAL;
    }
    return be->check(dev, quick, report, progress, ctx, summary);
}
