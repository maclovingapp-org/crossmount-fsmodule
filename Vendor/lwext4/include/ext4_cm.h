/*
 * Copyright (c) 2026 Macloving. GPL-2.0-or-later, see FSModule/LICENSE.
 *
 * CROSSMOUNT: inode-based entry points added to lwext4 for the Crossmount FS core.
 * Implemented in src/ext4_cm_ino.inc, which src/ext4.c includes at its end so these
 * functions can reuse ext4.c's static helpers (ext4_link, ext4_unlink,
 * ext4_trunc_inode, ext4_has_children).
 *
 * Nothing here touches lwext4's global device or mount-point tables: every volume owns
 * its own ext4_mountpoint, so several volumes can be mounted at once without a global
 * lock.
 *
 * All functions return 0 or a positive errno value, like the rest of lwext4.
 */
#ifndef EXT4_CM_H_
#define EXT4_CM_H_

#include <stdbool.h>
#include <stdint.h>

#include <ext4_config.h>
#include <ext4_types.h>
#include <ext4_fs.h>
#include <ext4_blockdev.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ext4_mountpoint;

struct ext4_mountpoint *ext4_cm_mp_alloc(void);
void ext4_cm_mp_free(struct ext4_mountpoint *mp);
struct ext4_fs *ext4_cm_mp_fs(struct ext4_mountpoint *mp);

/* Opens bd, reads and checks the superblock (no feature policy, no writes), binds a
 * block cache of about cache_bytes. Read-write mounts turn on write-back caching. */
int ext4_cm_mount(struct ext4_mountpoint *mp, struct ext4_blockdev *bd,
		  bool read_only, uint32_t cache_bytes);
/* Writes every dirty cached block to the device. */
int ext4_cm_flush(struct ext4_mountpoint *mp);
/* Flushes (read-write only), drops the cache and closes bd. Does not write the
 * superblock: the caller does that. */
int ext4_cm_umount(struct ext4_mountpoint *mp);

/* ext4_link: adds name -> child to parent. For a new directory (rename == false) it
 * also creates "." and ".." (htree root when dir_index is on) and fixes link counts.
 * rename == true moves an existing child: no link count change on the child; for a
 * directory, ".." is pointed at parent and parent gains a link. */
int ext4_cm_link(struct ext4_mountpoint *mp, struct ext4_inode_ref *parent,
		 struct ext4_inode_ref *child, const char *name, uint32_t len,
		 bool rename);
/* ext4_unlink: refuses a non-empty directory (ENOTEMPTY), removes the entry, drops the
 * parent's link for a directory child and the child's link count. */
int ext4_cm_unlink(struct ext4_mountpoint *mp, struct ext4_inode_ref *parent,
		   struct ext4_inode_ref *child, const char *name, uint32_t len);
/* ext4_trunc_inode: shrinks inode ino to new_size, freeing blocks. The caller must not
 * hold a reference to that inode. */
int ext4_cm_truncate(struct ext4_mountpoint *mp, uint32_t ino, uint64_t new_size);
/* ext4_has_children: true if a directory has entries other than "." and "..". */
int ext4_cm_has_children(bool *has_children, struct ext4_inode_ref *dir);

#ifdef __cplusplus
}
#endif

#endif /* EXT4_CM_H_ */
