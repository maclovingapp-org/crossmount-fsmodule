/*
 * Copyright (c) 2026 Macloving. GPL-2.0-or-later, see FSModule/LICENSE.
 *
 * CROSSMOUNT: lwext4 build configuration for the Crossmount FS core.
 * Included by ext4_config.h (CONFIG_USE_DEFAULT_CFG is not defined).
 */
#ifndef CROSSMOUNT_EXT4_GENERATED_CONFIG_H_
#define CROSSMOUNT_EXT4_GENERATED_CONFIG_H_

#define CONFIG_EXT_FEATURE_SET_LVL 4      /* F_SET_EXT4 */
#define CONFIG_JOURNALING_ENABLE 1        /* compiled in, never started by Crossmount */
#define CONFIG_XATTR_ENABLE 1
#define CONFIG_EXTENTS_ENABLE 1
#define CONFIG_HAVE_OWN_ERRNO 0           /* use the system errno values */
#define CONFIG_HAVE_OWN_OFLAGS 0
#define CONFIG_DEBUG_PRINTF 0             /* the library must never print */
#define CONFIG_DEBUG_ASSERT 1
#define CONFIG_HAVE_OWN_ASSERT 1
#define CONFIG_CM_ASSERT_TRAP 1           /* broken invariant: trap, no output */
#define CONFIG_BLOCK_DEV_ENABLE_STATS 0
#define CONFIG_BLOCK_DEV_CACHE_SIZE 64    /* unused: Crossmount sizes its cache per volume */
#define CONFIG_EXT4_BLOCKDEVS_COUNT 1     /* unused: Crossmount has no global device table */
#define CONFIG_EXT4_MOUNTPOINTS_COUNT 1   /* unused: Crossmount has no global mount table */
#define CONFIG_UNALIGNED_ACCESS 0
#define CONFIG_USE_USER_MALLOC 0

#endif
