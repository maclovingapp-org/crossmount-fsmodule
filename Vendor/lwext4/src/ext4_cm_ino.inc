/*
 * Copyright (c) 2026 Macloving. GPL-2.0-or-later, see FSModule/LICENSE.
 *
 * CROSSMOUNT: inode-based helpers for the Crossmount FS core (see include/ext4_cm.h).
 *
 * Included at the end of ext4.c so it can use ext4.c's static functions and its
 * struct ext4_mountpoint. Every volume allocates its own mount point; the global
 * s_bdevices / s_mp tables are never used.
 */

#include <ext4_cm.h>
#include <ext4_bcache.h>

struct ext4_mountpoint *ext4_cm_mp_alloc(void)
{
	return ext4_calloc(1, sizeof(struct ext4_mountpoint));
}

void ext4_cm_mp_free(struct ext4_mountpoint *mp)
{
	ext4_free(mp);
}

struct ext4_fs *ext4_cm_mp_fs(struct ext4_mountpoint *mp)
{
	return &mp->fs;
}

/* ext4_fs_init without its feature policy (the caller decides what is readable and
 * writable) and without its side effect of writing the superblock with the "errors"
 * state while mounted. */
static int ext4_cm_fs_init(struct ext4_fs *fs, struct ext4_blockdev *bdev,
			   bool read_only)
{
	int r, i;
	uint32_t bsize;

	fs->bdev = bdev;
	fs->read_only = read_only;

	r = ext4_sb_read(fs->bdev, &fs->sb);
	if (r != EOK)
		return r;

	if (!ext4_sb_check(&fs->sb))
		return ENOTSUP;

	bsize = ext4_sb_get_block_size(&fs->sb);
	if (bsize > EXT4_MAX_BLOCK_SIZE)
		return ENXIO;

	uint32_t blocks_id = bsize / sizeof(uint32_t);

	fs->inode_block_limits[0] = EXT4_INODE_DIRECT_BLOCK_COUNT;
	fs->inode_blocks_per_level[0] = 1;

	for (i = 1; i < 4; i++) {
		fs->inode_blocks_per_level[i] =
		    fs->inode_blocks_per_level[i - 1] * blocks_id;
		fs->inode_block_limits[i] = fs->inode_block_limits[i - 1] +
					    fs->inode_blocks_per_level[i];
	}
	return EOK;
}

int ext4_cm_mount(struct ext4_mountpoint *mp, struct ext4_blockdev *bd,
		  bool read_only, uint32_t cache_bytes)
{
	int r;
	uint32_t bsize, cnt;

	r = ext4_block_init(bd);
	if (r != EOK)
		return r;

	r = ext4_cm_fs_init(&mp->fs, bd, read_only);
	if (r != EOK) {
		ext4_block_fini(bd);
		return r;
	}

	bsize = ext4_sb_get_block_size(&mp->fs.sb);
	if (bsize % bd->bdif->ph_bsize) {
		ext4_block_fini(bd);
		return EINVAL;
	}
	ext4_block_set_lb_size(bd, bsize);

	cnt = cache_bytes / bsize;
	if (cnt < 64)
		cnt = 64;
	r = ext4_bcache_init_dynamic(&mp->bc, cnt, bsize);
	if (r != EOK) {
		ext4_block_fini(bd);
		return r;
	}

	r = ext4_block_bind_bcache(bd, &mp->bc);
	if (r != EOK) {
		ext4_bcache_fini_dynamic(&mp->bc);
		ext4_block_fini(bd);
		return r;
	}

	bd->fs = &mp->fs;
	mp->mounted = true;
	if (!read_only)
		ext4_block_cache_write_back(bd, 1);
	return EOK;
}

int ext4_cm_flush(struct ext4_mountpoint *mp)
{
	return ext4_block_cache_flush(mp->fs.bdev);
}

int ext4_cm_umount(struct ext4_mountpoint *mp)
{
	int r = EOK;
	struct ext4_blockdev *bd = mp->fs.bdev;

	if (!mp->fs.read_only)
		r = ext4_block_cache_flush(bd);

	ext4_bcache_cleanup(&mp->bc);
	ext4_bcache_fini_dynamic(&mp->bc);
	bd->cache_write_back = 0;

	int r2 = ext4_block_fini(bd);
	bd->fs = NULL;
	bd->bc = NULL;
	mp->mounted = false;
	return r != EOK ? r : r2;
}

int ext4_cm_link(struct ext4_mountpoint *mp, struct ext4_inode_ref *parent,
		 struct ext4_inode_ref *child, const char *name, uint32_t len,
		 bool rename)
{
	return ext4_link(mp, parent, child, name, len, rename);
}

int ext4_cm_unlink(struct ext4_mountpoint *mp, struct ext4_inode_ref *parent,
		   struct ext4_inode_ref *child, const char *name, uint32_t len)
{
	return ext4_unlink(mp, parent, child, name, len);
}

int ext4_cm_truncate(struct ext4_mountpoint *mp, uint32_t ino, uint64_t new_size)
{
	return ext4_trunc_inode(mp, ino, new_size);
}

int ext4_cm_has_children(bool *has_children, struct ext4_inode_ref *dir)
{
	return ext4_has_children(has_children, dir);
}
