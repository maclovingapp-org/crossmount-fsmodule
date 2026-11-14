# lwext4 (Vendor/lwext4, gkostka/lwext4 58bcf89 with the Crossmount changes listed in
# Vendor/lwext4/PATCHES.md). Defines the static library target `lwext4`.
#
# Configuration lives in Vendor/lwext4/include/generated/ext4_config.h (debug output
# off, asserts trap without printing). Only the core library sources are built; the
# blockdev/ examples and mkfs are not used.
set(LWEXT4_DIR ${CMAKE_CURRENT_LIST_DIR}/../Vendor/lwext4)

add_library(lwext4 STATIC
  ${LWEXT4_DIR}/src/ext4.c
  ${LWEXT4_DIR}/src/ext4_balloc.c
  ${LWEXT4_DIR}/src/ext4_bcache.c
  ${LWEXT4_DIR}/src/ext4_bitmap.c
  ${LWEXT4_DIR}/src/ext4_block_group.c
  ${LWEXT4_DIR}/src/ext4_blockdev.c
  ${LWEXT4_DIR}/src/ext4_crc32.c
  ${LWEXT4_DIR}/src/ext4_debug.c
  ${LWEXT4_DIR}/src/ext4_dir.c
  ${LWEXT4_DIR}/src/ext4_dir_idx.c
  ${LWEXT4_DIR}/src/ext4_extent.c
  ${LWEXT4_DIR}/src/ext4_fs.c
  ${LWEXT4_DIR}/src/ext4_hash.c
  ${LWEXT4_DIR}/src/ext4_ialloc.c
  ${LWEXT4_DIR}/src/ext4_inode.c
  ${LWEXT4_DIR}/src/ext4_journal.c
  ${LWEXT4_DIR}/src/ext4_super.c
  ${LWEXT4_DIR}/src/ext4_trans.c
  ${LWEXT4_DIR}/src/ext4_xattr.c)

target_include_directories(lwext4 PUBLIC ${LWEXT4_DIR}/include)
# ext4_cm_ino.inc is included by ext4.c; tell the build about it so edits rebuild ext4.c.
set_source_files_properties(${LWEXT4_DIR}/src/ext4.c PROPERTIES
  OBJECT_DEPENDS ${LWEXT4_DIR}/src/ext4_cm_ino.inc)
# Vendored code: keep the build quiet without touching its sources.
target_compile_options(lwext4 PRIVATE
  -Wno-unused-parameter -Wno-unused-variable -Wno-unused-function
  -Wno-sign-compare -Wno-implicit-fallthrough -Wno-unused-but-set-variable
  -Wno-missing-field-initializers)
