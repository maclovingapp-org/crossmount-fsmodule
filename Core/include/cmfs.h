/*
 * cmfs.h - Crossmount file system core.
 *
 * One inode-based C interface over two file system libraries:
 *   - NTFS through libntfs-3g (Vendor/ntfs-3g)
 *   - ext2, ext3 and ext4 through lwext4 (Vendor/lwext4)
 *
 * The FSKit module (Extension/) and the command-line tool (Tools/cmfs-tool.c) are the only
 * callers. Neither knows which library serves a volume.
 *
 * Copyright (c) 2026 Macloving
 *
 * This program is free software; you can redistribute it and/or modify it under the terms of
 * the GNU General Public License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version. See FSModule/LICENSE.
 *
 * Conventions
 *   - Every function returns 0 on success or a negative errno value (-ENOENT, -EROFS, ...).
 *   - Names are UTF-8 byte strings with an explicit length and no NUL requirement. The
 *     caller has already normalised them (NFC); backends never see "." or "..".
 *   - Every call on a volume is serialised by the volume's own lock, so callers may call
 *     from any thread. Calls on different volumes run in parallel.
 *   - Nothing here ever repairs a volume. A volume that is not safe to write mounts
 *     read-only or not at all, and says why in a cmfs_assessment.
 */
#ifndef CMFS_H
#define CMFS_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------------------------------
 * Device
 * ------------------------------------------------------------------------------------- */

/* The block device a volume lives on. The FSKit module fills this from an
 * FSBlockDeviceResource; the tool fills it from a disk image file.
 *
 * read and write are only ever called with offset and length that are multiples of
 * sector_size: the core's own I/O layer (cmfs_dev_pread/cmfs_dev_pwrite) does the
 * read-modify-write for anything unaligned. They return 0 when the whole range was
 * transferred, or a negative errno. */
typedef struct cmfs_device {
    void *ctx;
    uint64_t size_bytes;
    uint32_t sector_size;  /* 512 or 4096 */
    int writable;          /* 0 if the device itself is read-only */
    int (*read)(void *ctx, uint64_t offset, void *buf, size_t len);
    int (*write)(void *ctx, uint64_t offset, const void *buf, size_t len);
    int (*flush)(void *ctx); /* make every completed write durable */
} cmfs_device;

/* Unaligned, any-length I/O on top of the device callbacks. For backends. */
int cmfs_dev_pread(const cmfs_device *dev, uint64_t offset, void *buf, size_t len);
int cmfs_dev_pwrite(const cmfs_device *dev, uint64_t offset, const void *buf, size_t len);
int cmfs_dev_flush(const cmfs_device *dev);

/* ---------------------------------------------------------------------------------------
 * Probe
 * ------------------------------------------------------------------------------------- */

typedef enum cmfs_format {
    CMFS_FMT_UNKNOWN = 0,
    CMFS_FMT_NTFS = 1,
    CMFS_FMT_EXT2 = 2,
    CMFS_FMT_EXT3 = 3,
    CMFS_FMT_EXT4 = 4,
    CMFS_FMT_BITLOCKER = 10, /* recognised so it can be explained, never mounted */
    CMFS_FMT_LUKS = 11       /* recognised so it can be explained, never mounted */
} cmfs_format;

typedef struct cmfs_probe_info {
    cmfs_format format;
    char label[256];   /* UTF-8, may be empty */
    char uuid[40];     /* canonical text form; NTFS: 16 hex digits of the serial number */
    uint64_t size_bytes;
    uint32_t block_size;
} cmfs_probe_info;

/* Reads only the boot sector or superblock. Returns 0 and fills info when the format is
 * recognised (including BitLocker and LUKS), -EINVAL when it is not. */
int cmfs_probe(const cmfs_device *dev, cmfs_probe_info *info);

const char *cmfs_format_name(cmfs_format format); /* "NTFS", "ext4", ... */

/* ---------------------------------------------------------------------------------------
 * Safety assessment
 * ------------------------------------------------------------------------------------- */

enum {
    CMFS_ISSUE_HIBERNATED          = 1u << 0, /* Windows hibernated: hiberfil.sys holds a session */
    CMFS_ISSUE_FAST_STARTUP        = 1u << 1, /* Windows shut down with Fast Startup; metadata kept in Windows' cache */
    CMFS_ISSUE_UNCLEAN_LOGFILE     = 1u << 2, /* NTFS $LogFile not clean (not removed safely) */
    CMFS_ISSUE_DIRTY               = 1u << 3, /* NTFS dirty flag, or ext state not "clean" */
    CMFS_ISSUE_JOURNAL_REPLAY      = 1u << 4, /* ext3/ext4 journal needs recovery */
    CMFS_ISSUE_ERRORS              = 1u << 5, /* ext "errors detected" state */
    CMFS_ISSUE_RO_FEATURES         = 1u << 6, /* features that can be read but not written */
    CMFS_ISSUE_UNSUPPORTED         = 1u << 7, /* features that cannot be read at all */
    CMFS_ISSUE_ENCRYPTED           = 1u << 8, /* BitLocker or LUKS */
    CMFS_ISSUE_DEVICE_READONLY     = 1u << 9, /* the device itself is write-protected */
    CMFS_ISSUE_NEEDS_CHECK         = 1u << 10 /* ext: mount count or check interval passed (advice only, writable) */
};

typedef struct cmfs_assessment {
    uint32_t issues;   /* CMFS_ISSUE_* */
    int can_mount;     /* 1 if it can be mounted at all (read-only at least) */
    int can_write;     /* 1 if it is safe to mount read-write */
    char detail[512];  /* short technical detail for logs and the check report; no paths, no file names */
} cmfs_assessment;

/* Decides whether a volume can be mounted, and whether read-write is safe. Read-only:
 * never writes to the device. */
int cmfs_assess(const cmfs_device *dev, cmfs_assessment *out);

/* ---------------------------------------------------------------------------------------
 * Volumes
 * ------------------------------------------------------------------------------------- */

typedef struct cmfs_volume cmfs_volume;
typedef uint64_t cmfs_ino;

#define CMFS_MOUNT_RDONLY 0x1

/* Mounts the volume. Without CMFS_MOUNT_RDONLY, a volume whose assessment says it is not
 * safe to write is refused with -EROFS (and *assessment says why); the caller then decides
 * whether to mount read-only. The device struct must stay valid until cmfs_unmount. */
int cmfs_mount(const cmfs_device *dev, int flags, cmfs_volume **out, cmfs_assessment *assessment);

/* Writes everything back, marks the volume clean (if it was mounted read-write) and frees
 * it. After it returns the volume is consistent on disk. */
int cmfs_unmount(cmfs_volume *vol);

/* Writes every cached change to the device and flushes the device. */
int cmfs_sync(cmfs_volume *vol);

int cmfs_is_readonly(const cmfs_volume *vol);
cmfs_format cmfs_volume_format(const cmfs_volume *vol);
cmfs_ino cmfs_root_ino(const cmfs_volume *vol); /* ext: 2, NTFS: 5 */
int cmfs_case_sensitive(const cmfs_volume *vol); /* ext: 1, NTFS: 0 (case-preserving) */
int cmfs_volume_label(cmfs_volume *vol, char *buf, size_t size);

typedef struct cmfs_statfs {
    uint64_t block_size;
    uint64_t total_blocks;
    uint64_t free_blocks;
    uint64_t avail_blocks;  /* free minus reserved blocks */
    uint64_t total_files;
    uint64_t free_files;
    uint32_t max_name_len;  /* in UTF-8 bytes the backend accepts (ext 255, NTFS 255 UTF-16 units -> report 765) */
    uint64_t max_file_size;
} cmfs_statfs;

int cmfs_statfs_get(cmfs_volume *vol, cmfs_statfs *out);

/* ---------------------------------------------------------------------------------------
 * Items
 * ------------------------------------------------------------------------------------- */

/* The values match FSKit's FSItem.ItemType on purpose. */
enum cmfs_type {
    CMFS_T_UNKNOWN = 0,
    CMFS_T_FILE = 1,
    CMFS_T_DIR = 2,
    CMFS_T_SYMLINK = 3,
    CMFS_T_FIFO = 4,
    CMFS_T_CHR = 5,
    CMFS_T_BLK = 6,
    CMFS_T_SOCK = 7
};

/* Item flags, mapped to BSD st_flags by the FSKit layer. */
enum {
    CMFS_FLAG_HIDDEN     = 1u << 0, /* NTFS hidden attribute -> UF_HIDDEN */
    CMFS_FLAG_READONLY   = 1u << 1, /* NTFS read-only attribute (also clears write bits in mode) */
    CMFS_FLAG_SYSTEM     = 1u << 2, /* NTFS system attribute */
    CMFS_FLAG_ARCHIVE    = 1u << 3, /* NTFS archive attribute */
    CMFS_FLAG_COMPRESSED = 1u << 4, /* NTFS compressed: readable, not writable */
    CMFS_FLAG_ENCRYPTED  = 1u << 5, /* NTFS EFS: not readable */
    CMFS_FLAG_SPARSE     = 1u << 6,
    CMFS_FLAG_IMMUTABLE  = 1u << 7, /* ext immutable -> UF_IMMUTABLE */
    CMFS_FLAG_APPEND     = 1u << 8, /* ext append-only -> UF_APPEND */
    CMFS_FLAG_NODUMP     = 1u << 9  /* ext nodump -> UF_NODUMP */
};

typedef struct cmfs_attr {
    cmfs_ino ino;
    uint32_t type;       /* enum cmfs_type */
    uint32_t mode;       /* permission bits only (07777); type is in .type */
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;
    uint32_t flags;      /* CMFS_FLAG_* */
    uint64_t size;       /* bytes; for a symlink, the length of its target */
    uint64_t alloc_size; /* bytes actually allocated on disk */
    uint64_t generation;
    struct timespec atime;
    struct timespec mtime;
    struct timespec ctime;
    struct timespec btime; /* creation time; zero if the format has none */
} cmfs_attr;

int cmfs_getattr(cmfs_volume *vol, cmfs_ino ino, cmfs_attr *out);

/* Looks a name up in a directory. NTFS lookups ignore case like Windows does; ext lookups
 * are exact. -ENOENT if it is not there. */
int cmfs_lookup(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen, cmfs_attr *out);

/* Called once per entry, in on-disk order, never for "." or "..". Return nonzero to stop
 * (the entry was not consumed; the next call resumes at its cookie). next_cookie resumes
 * the listing after this entry. Cookie 0 starts at the beginning. Cookies stay valid while
 * the directory is unchanged. */
typedef int (*cmfs_readdir_cb)(void *ctx, const char *name, size_t namelen, cmfs_ino ino,
                               uint32_t type, uint64_t cookie, uint64_t next_cookie);

/* Lists a directory from cookie. Hidden metadata (NTFS $MFT and friends) is never listed. */
int cmfs_readdir(cmfs_volume *vol, cmfs_ino dir, uint64_t cookie, cmfs_readdir_cb cb, void *ctx);

/* mode holds permission bits; uid/gid of the new item follow the parent directory (ext). */
int cmfs_create(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen, uint32_t mode, cmfs_attr *out);
int cmfs_mkdir(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen, uint32_t mode, cmfs_attr *out);
int cmfs_symlink(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen,
                 const char *target, size_t targetlen, cmfs_attr *out);
int cmfs_link(cmfs_volume *vol, cmfs_ino ino, cmfs_ino dir, const char *name, size_t namelen, cmfs_attr *out);

/* Removes a non-directory entry. The inode is freed when its last link goes. */
int cmfs_unlink(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen);
/* Removes an empty directory; -ENOTEMPTY otherwise. */
int cmfs_rmdir(cmfs_volume *vol, cmfs_ino dir, const char *name, size_t namelen);

/* POSIX rename: replaces an existing destination (a file over a file, an empty directory
 * over a directory), moves directories between parents (fixing ".."), refuses to move a
 * directory into itself (-EINVAL). Renaming to a name that differs only in case works on
 * NTFS. */
int cmfs_rename(cmfs_volume *vol, cmfs_ino srcdir, const char *srcname, size_t srclen,
                cmfs_ino dstdir, const char *dstname, size_t dstlen);

int cmfs_readlink(cmfs_volume *vol, cmfs_ino ino, char *buf, size_t size, size_t *len);

int cmfs_read(cmfs_volume *vol, cmfs_ino ino, uint64_t offset, void *buf, size_t len, size_t *done);
/* Writing past the end grows the file; the gap reads as zeros (sparse where the format allows). */
int cmfs_write(cmfs_volume *vol, cmfs_ino ino, uint64_t offset, const void *buf, size_t len, size_t *done);
int cmfs_truncate(cmfs_volume *vol, cmfs_ino ino, uint64_t size);

enum {
    CMFS_SET_MODE  = 1u << 0,
    CMFS_SET_UID   = 1u << 1,
    CMFS_SET_GID   = 1u << 2,
    CMFS_SET_ATIME = 1u << 3,
    CMFS_SET_MTIME = 1u << 4,
    CMFS_SET_CTIME = 1u << 5,
    CMFS_SET_BTIME = 1u << 6,
    CMFS_SET_FLAGS = 1u << 7  /* only CMFS_FLAG_HIDDEN, READONLY, IMMUTABLE, APPEND, NODUMP are settable */
};

/* Applies the fields named in mask. Returns the attributes after the change in *out. */
int cmfs_setattr(cmfs_volume *vol, cmfs_ino ino, uint32_t mask, const cmfs_attr *in, cmfs_attr *out);

/* Extended attributes, named as macOS names them ("com.apple.FinderInfo", "user.x").
 * ext stores them in the "user." namespace (macOS names gain the "user." prefix on disk
 * unless they already have it). NTFS stores them as named data streams, the way ntfs-3g
 * does with streams_interface=xattr. Pass buf == NULL to learn the size. */
int cmfs_getxattr(cmfs_volume *vol, cmfs_ino ino, const char *name, void *buf, size_t size, size_t *len);
#define CMFS_XATTR_CREATE  0x1 /* fail with -EEXIST if it exists */
#define CMFS_XATTR_REPLACE 0x2 /* fail with -ENOATTR if it does not */
int cmfs_setxattr(cmfs_volume *vol, cmfs_ino ino, const char *name, const void *value, size_t size, int flags);
/* NUL-separated list of names, as listxattr(2). */
int cmfs_listxattr(cmfs_volume *vol, cmfs_ino ino, char *buf, size_t size, size_t *len);
int cmfs_removexattr(cmfs_volume *vol, cmfs_ino ino, const char *name);

/* Hints. close: the last open reference went away (flush that file's data). forget: no one
 * holds the item any more (drop cached state). Both are optional to act on. */
int cmfs_close(cmfs_volume *vol, cmfs_ino ino);
int cmfs_forget(cmfs_volume *vol, cmfs_ino ino);

/* ---------------------------------------------------------------------------------------
 * Health check (read-only)
 * ------------------------------------------------------------------------------------- */

enum cmfs_severity { CMFS_SEV_INFO = 0, CMFS_SEV_WARNING = 1, CMFS_SEV_PROBLEM = 2 };

/* code is a short stable identifier ("ntfs.dirty", "ext.journal-replay", "tree.unreadable");
 * message is one plain English sentence with no file names or paths. */
typedef void (*cmfs_report_cb)(void *ctx, int severity, const char *code, const char *message);
/* Progress from 0 to 1000; return nonzero to cancel. */
typedef int (*cmfs_progress_cb)(void *ctx, int permille);

typedef struct cmfs_check_summary {
    uint64_t directories;
    uint64_t files;
    uint64_t symlinks;
    uint64_t bytes_in_files;
    uint32_t problems;
    uint32_t warnings;
    int complete;     /* 0 if cancelled or stopped early */
} cmfs_check_summary;

/* quick != 0: state flags only (what the system's pre-mount check needs).
 * quick == 0: also walks every directory and reads every inode's metadata.
 * Never writes. Returns 0 when it ran (look at summary->problems), negative errno when it
 * could not run at all. */
int cmfs_check(const cmfs_device *dev, int quick, cmfs_report_cb report, cmfs_progress_cb progress,
               void *ctx, cmfs_check_summary *summary);

/* Library versions for the About box of the module and logs. */
const char *cmfs_version(void);

#ifdef __cplusplus
}
#endif

#endif /* CMFS_H */
