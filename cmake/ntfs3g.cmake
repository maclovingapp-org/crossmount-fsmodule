# ntfs3g.cmake - the vendored libntfs-3g 2026.12.17 as the static library target `ntfs3g`.
#
# No autotools: Vendor/ntfs-3g/config.h is hand-written for macOS 26+ on arm64.
# win32_io.c is left out (Windows only). unix_io.c is kept: the core never uses it (it brings
# its own device operations over cmfs_device), but the test tools mkntfs and ntfsfix open
# image files through it.
#
# Vendored code keeps its own warning level: it is built with -w so that the core's
# -Wall -Wextra output stays readable. The core (Core/src) is built with full warnings.

set(NTFS3G_DIR ${CMAKE_CURRENT_SOURCE_DIR}/Vendor/ntfs-3g)

set(NTFS3G_SOURCES
  ${NTFS3G_DIR}/libntfs-3g/acls.c
  ${NTFS3G_DIR}/libntfs-3g/attrib.c
  ${NTFS3G_DIR}/libntfs-3g/attrlist.c
  ${NTFS3G_DIR}/libntfs-3g/bitmap.c
  ${NTFS3G_DIR}/libntfs-3g/bootsect.c
  ${NTFS3G_DIR}/libntfs-3g/cache.c
  ${NTFS3G_DIR}/libntfs-3g/collate.c
  ${NTFS3G_DIR}/libntfs-3g/compat.c
  ${NTFS3G_DIR}/libntfs-3g/compress.c
  ${NTFS3G_DIR}/libntfs-3g/debug.c
  ${NTFS3G_DIR}/libntfs-3g/device.c
  ${NTFS3G_DIR}/libntfs-3g/dir.c
  ${NTFS3G_DIR}/libntfs-3g/ea.c
  ${NTFS3G_DIR}/libntfs-3g/efs.c
  ${NTFS3G_DIR}/libntfs-3g/index.c
  ${NTFS3G_DIR}/libntfs-3g/inode.c
  ${NTFS3G_DIR}/libntfs-3g/ioctl.c
  ${NTFS3G_DIR}/libntfs-3g/lcnalloc.c
  ${NTFS3G_DIR}/libntfs-3g/logfile.c
  ${NTFS3G_DIR}/libntfs-3g/logging.c
  ${NTFS3G_DIR}/libntfs-3g/mft.c
  ${NTFS3G_DIR}/libntfs-3g/misc.c
  ${NTFS3G_DIR}/libntfs-3g/mst.c
  ${NTFS3G_DIR}/libntfs-3g/object_id.c
  ${NTFS3G_DIR}/libntfs-3g/realpath.c
  ${NTFS3G_DIR}/libntfs-3g/reparse.c
  ${NTFS3G_DIR}/libntfs-3g/runlist.c
  ${NTFS3G_DIR}/libntfs-3g/security.c
  ${NTFS3G_DIR}/libntfs-3g/unistr.c
  ${NTFS3G_DIR}/libntfs-3g/unix_io.c
  ${NTFS3G_DIR}/libntfs-3g/volume.c
  ${NTFS3G_DIR}/libntfs-3g/xattrs.c)

add_library(ntfs3g STATIC ${NTFS3G_SOURCES})
target_include_directories(ntfs3g
  PUBLIC ${NTFS3G_DIR}/include             # consumers: #include <ntfs-3g/volume.h>
  PRIVATE ${NTFS3G_DIR}/include/ntfs-3g ${NTFS3G_DIR})
target_compile_definitions(ntfs3g PRIVATE HAVE_CONFIG_H)
target_compile_options(ntfs3g PRIVATE -w -fno-strict-aliasing)

# The NTFS backend must see the library's structures exactly as the library was built
# (struct ntfs_volume depends on XATTR_MAPPINGS, endianness on HAVE_MACHINE_ENDIAN_H), so it
# gets the same config.h. Only that one source file: the ext4 backend never sees it.
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/Core/src/cmfs_ntfs.c PROPERTIES
  COMPILE_DEFINITIONS HAVE_CONFIG_H
  INCLUDE_DIRECTORIES ${NTFS3G_DIR})
