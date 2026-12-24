# Crossmount changes to the vendored lwext4

Upstream: gkostka/lwext4 master 58bcf89 (see `VERSION`). Every change is marked
`CROSSMOUNT` in the source. Nothing else was modified.

## Added files

| File | What | Why |
| --- | --- | --- |
| `include/generated/ext4_config.h` | Build configuration (read by `ext4_config.h`) | Debug printing off (the library must never print), asserts trap silently, system errno/oflags, no global device/mount tables in use. |
| `include/ext4_cm.h` | Prototypes of the inode-based entry points | Public header for `cmfs_ext4.c`. |
| `src/ext4_cm_ino.inc` | Inode-based helpers: per-volume mount point, mount/flush/unmount, `ext4_cm_link`, `ext4_cm_unlink`, `ext4_cm_truncate`, `ext4_cm_has_children` | lwext4's high-level API is path-based and uses global tables. These wrappers reuse ext4.c's static `ext4_link`, `ext4_unlink`, `ext4_trunc_inode`, `ext4_has_children` on inode references, and give every volume its own `struct ext4_mountpoint`, so several volumes can be mounted at once without a global lock. The mount path replaces `ext4_fs_init`'s feature policy (Crossmount decides what is readable/writable) and does not write the superblock (`ext4_fs_init` marks a mounted volume with the "errors" state). |
| `PATCHES.md` | This file | |

## Changed files

| File | What | Why |
| --- | --- | --- |
| `src/ext4.c` | One line at the end: `#include "ext4_cm_ino.inc"` | See above. |
| `include/ext4_types.h` | Named `prj_quota_inum` and `checksum_seed` (the first two words of `padding[100]`, now `padding[98]`; layout unchanged). Added `EXT4_FINCOM_CSUM_SEED` (0x2000, Linux's name; lwext4 calls it `BG_USE_META_CSUM`). | Needed for metadata_csum_seed. |
| `include/ext4_super.h` | Added `ext4_sb_csum_seed()`: `s_checksum_seed` when csum_seed is set, else crc32c(~0, uuid). | mke2fs 1.47 turns on metadata_csum_seed by default; lwext4 always seeded checksums with crc32c(uuid), which is wrong once the UUID has been changed (tune2fs -U) on such a volume. |
| `src/ext4_balloc.c`, `src/ext4_dir.c`, `src/ext4_dir_idx.c`, `src/ext4_extent.c`, `src/ext4_fs.c` (2 places), `src/ext4_ialloc.c`, `src/ext4_xattr.c` | `crc32c(~0, uuid)` replaced by `ext4_sb_csum_seed(sb)` | Same. |
| `src/ext4_inode.c` | `ext4_inode_get_file_acl`: high 16 bits shifted by 32, not 16 | Bug: xattr block numbers above 2^32 were wrong on 64bit file systems. |
| `src/ext4_fs.c`, `include/ext4_fs.h` | `ext4_fs_set_inode_data_block_index` no longer static, declared in the header | lwext4's `ext4_fs_init_inode_dblk_idx` does not allocate holes in block-mapped (ext2/ext3) files (it returns block 0, and `ext4_fwrite` then writes to block 0). The backend allocates hole blocks itself with this function. |
| `src/ext4_ialloc.c` | `ext4_ialloc_alloc_inode`: advance to the next group when a group's bitmap is full but its descriptor claims free inodes | Bug: endless loop on such an inconsistent group. |
| `src/ext4_bcache.c` | `ext4_bcache_invalidate_lba`: start at the first cached block >= `from` (`RB_NFIND`) | Bug: a range was only invalidated when its first block happened to be cached, so a stale dirty metadata block inside a freed range could later be flushed over reused data. |
| `include/ext4_debug.h` | `CONFIG_CM_ASSERT_TRAP`: `ext4_assert` calls `__builtin_trap()` | lwext4's own assert prints to stdout and then spins forever; continuing with a broken invariant on a disk being written is worse than stopping. |
| `src/ext4_dir_idx.c` `ext4_dir_dx_split_index` | Subtract the dx tail before computing a new index node's limit | Bug: on metadata_csum volumes every new second-level htree index node got a limit one too high (entries could overwrite the checksum tail) and every later lookup rejected the node as a bad index. Found by the 5000-file directory test on 1 KiB-block ext4. |
| `src/ext4_dir_idx.c` `ext4_dir_dx_get_leaf` | On every error, release the path blocks above the deepest one and leave exactly one reference (in `*root_block`) for the caller; load the child into a temporary first | Bug: the limit check released the deepest block and the caller released it again (double free, assert), and other errors leaked the path. |
| `src/ext4_dir_idx.c` `ext4_dir_dx_add_entry` | get_leaf failure: release only the root block and return the real error; split_index failure: skip the not-yet-loaded target block; keep I/O errors | Bug: released an uninitialised path pointer and an uninitialised block on these error paths. |
| `src/ext4_dir_idx.c` `ext4_dir_dx_find_entry` | Return get_leaf's error instead of always `EXT4_ERR_BAD_DX_DIR` | An I/O error must not be treated as a damaged index (which makes lwext4 clear the index flag). |
| `src/ext4_fs.c` `ext4_fs_get_descriptor_block` | meta_bg: the descriptor block is in the first group of the meta-group | Bug: lwext4 looked in group bgid itself, reading data blocks as group descriptors on meta_bg volumes (crash on the first write). |
| `src/ext4_balloc.c`, `include/ext4_balloc.h` | New `ext4_balloc_try_alloc_run`: allocate the free blocks that follow a block, within its group, in one bitmap pass | Speed: per-block allocation recomputed the crc32c of a whole bitmap block twice per block. |
| `src/ext4_extent.c` `ext4_new_meta_blocks` | When the caller asks for a count (data allocation), extend the first block into a run with `ext4_balloc_try_alloc_run`, capped at one initialized extent (32768 blocks) and the end of the volume | Speed: lwext4 allocated one block per extent operation. 1 GB sequential write went from 104 MB/s (CPU-bound) to ~760 MB/s; files are laid out in long extents. |
| `src/ext4_crc32.c` `ext4_crc32c` | ARMv8 CRC32C instructions when `__ARM_FEATURE_CRC32` is defined (always on Apple silicon); table code otherwise | Speed; identical results (same reflected polynomial, no final inversion). |

## Safety fixes taken from upstream (2026-12-24)

The rest of upstream's changes since 58bcf89 are not included. These four were applied as they are (without their tests):

| Upstream commit | Files | What |
| --- | --- | --- |
| `4cd3485` | `src/ext4_extent.c` | Checks extent headers against the buffer that holds them, and the tree root in the inode. A crafted disk could make the lookup read past the block (found here with `Tests/fuzz.sh`). |
| `35a8dde` | `src/ext4.c`, `src/ext4_dir.c`, `src/ext4_dir_idx.c` | Checks directory entries before using them. |
| `7a8b587` | `src/ext4_super.c` | Refuses 64bit volumes with group descriptors under 64 bytes. |
| `03522be` | `src/ext4_fs.c`, `src/ext4_mkfs.c` | Refuses file system blocks smaller than the device's. |

One more of our own, marked `CROSSMOUNT`: `src/ext4_balloc.c` refuses to free blocks outside the volume, or a
group's own bitmap, when a damaged inode asks for it. (Referenced blocks can't be refused as well: removing an extent
leaf frees it while it is still held.)

## Not used

`ext4_xattr.c` is compiled (ext4.c's path API refers to it) but the backend has its own
xattr code: lwext4's has several bugs (it modifies a shared xattr block in place after
copying it, removes in-inode entries through an uninitialised search context, fails
`get` with EIO when the in-inode area has no xattr header yet, appends block entries
unsorted although the kernel looks them up assuming sorted order, and never falls back
to the block when the in-inode area is full). The journal code (`ext4_journal.c`) is
compiled but never started. `ext4_mkfs.c` and `ext4_mbr.c` are not built.
