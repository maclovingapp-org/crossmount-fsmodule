/*
 * cmfs_internal.h - the contract between the common layer (cmfs.c) and a backend
 * (cmfs_ntfs.c, cmfs_ext4.c).
 *
 * Copyright (c) 2026 Macloving. GPL-2.0-or-later, see FSModule/LICENSE.
 *
 * The common layer takes the volume lock before calling any backend function that gets a
 * cmfs_volume, so backends are single-threaded per volume and need no locking of their own.
 */
#ifndef CMFS_INTERNAL_H
#define CMFS_INTERNAL_H

#include <pthread.h>
#include "cmfs.h"

typedef struct cmfs_backend cmfs_backend;

struct cmfs_volume {
    pthread_mutex_t lock;
    const cmfs_device *dev;
    const cmfs_backend *be;
    void *priv;              /* backend state */
    cmfs_format format;
    int readonly;
    cmfs_ino root;
    int case_sensitive;
};

struct cmfs_backend {
    const char *name;

    /* Recognise the format from the boot sector or superblock. 0 if recognised. */
    int (*probe)(const cmfs_device *dev, cmfs_probe_info *info);
    int (*assess)(const cmfs_device *dev, cmfs_assessment *out);
    /* Fill vol->priv, vol->root, vol->case_sensitive, vol->readonly. flags as cmfs_mount. */
    int (*mount)(cmfs_volume *vol, int flags, cmfs_assessment *assessment);
    int (*unmount)(cmfs_volume *vol);
    int (*sync)(cmfs_volume *vol);
    int (*label)(cmfs_volume *vol, char *buf, size_t size);
    int (*statfs)(cmfs_volume *vol, cmfs_statfs *out);

    int (*getattr)(cmfs_volume *vol, cmfs_ino ino, cmfs_attr *out);
    int (*lookup)(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen, cmfs_attr *out);
    int (*readdir)(cmfs_volume *vol, cmfs_ino dir, uint64_t cookie, cmfs_readdir_cb cb, void *ctx);
    int (*create)(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen, uint32_t mode, cmfs_attr *out);
    int (*mkdir)(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen, uint32_t mode, cmfs_attr *out);
    int (*symlink)(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen,
                   const char *target, size_t targetlen, cmfs_attr *out);
    int (*link)(cmfs_volume *vol, cmfs_ino ino, cmfs_ino dir, const char *name, size_t namelen, cmfs_attr *out);
    int (*unlink)(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen);
    int (*rmdir)(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen);
    int (*rename)(cmfs_volume *vol, cmfs_ino srcdir, const char *srcname, size_t srclen,
                  cmfs_ino dstdir, const char *dstname, size_t dstlen);
    int (*readlink)(cmfs_volume *vol, cmfs_ino ino, char *buf, size_t size, size_t *len);
    int (*read)(cmfs_volume *vol, cmfs_ino ino, uint64_t offset, void *buf, size_t len, size_t *done);
    int (*write)(cmfs_volume *vol, cmfs_ino ino, uint64_t offset, const void *buf, size_t len, size_t *done);
    int (*truncate)(cmfs_volume *vol, cmfs_ino ino, uint64_t size);
    int (*setattr)(cmfs_volume *vol, cmfs_ino ino, uint32_t mask, const cmfs_attr *in, cmfs_attr *out);
    int (*getxattr)(cmfs_volume *vol, cmfs_ino ino, const char *name, void *buf, size_t size, size_t *len);
    int (*setxattr)(cmfs_volume *vol, cmfs_ino ino, const char *name, const void *value, size_t size, int flags);
    int (*listxattr)(cmfs_volume *vol, cmfs_ino ino, char *buf, size_t size, size_t *len);
    int (*removexattr)(cmfs_volume *vol, cmfs_ino ino, const char *name);
    int (*close)(cmfs_volume *vol, cmfs_ino ino);   /* may be NULL */
    int (*forget)(cmfs_volume *vol, cmfs_ino ino);  /* may be NULL */

    int (*check)(const cmfs_device *dev, int quick, cmfs_report_cb report, cmfs_progress_cb progress,
                 void *ctx, cmfs_check_summary *summary);
};

extern const cmfs_backend cmfs_ntfs_backend;
extern const cmfs_backend cmfs_ext4_backend;

/* Helpers shared by backends (cmfs.c). */
void cmfs_detail(cmfs_assessment *a, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void cmfs_report(cmfs_report_cb cb, void *ctx, cmfs_check_summary *s, int severity, const char *code,
                 const char *fmt, ...) __attribute__((format(printf, 6, 7)));

/* Windows-safe names for NTFS (cmfs_names.c).
 *
 * Characters Windows forbids in names (control characters 0x01-0x1F, " * / : < > ? \ |) and
 * a trailing space or period are stored as the Services for Macintosh private-use code points
 * (U+F001-U+F01F, U+F020-U+F029), the same mapping Apple's SMB client and Windows' own
 * Services for Macintosh use, so Windows shows them and macOS gets the original back.
 * Reserved device names (CON, PRN, AUX, NUL, COM1-9, LPT1-9, with or without an extension)
 * are refused with -EINVAL. */
int cmfs_name_to_ntfs(const char *utf8, size_t len, uint16_t **out_utf16, int *out_len); /* free() the result */
int cmfs_name_from_ntfs(const uint16_t *utf16, int len, char *out, size_t outsize, size_t *outlen);
int cmfs_name_is_reserved_windows(const uint16_t *utf16, int len);

#endif /* CMFS_INTERNAL_H */
