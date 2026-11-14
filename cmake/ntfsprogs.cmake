# ntfsprogs.cmake - test-only tools from the vendored ntfsprogs, linked against `ntfs3g`.
#
#   mkntfs   makes the fixture images (Tests/make-ntfs-fixtures.sh)
#   ntfsfix  checks images; the tests only ever run it with -n (no action)
#
# Never shipped: the Xcode extension links libcmfs_all.a, which contains neither.

set(NTFSPROGS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/Vendor/ntfs-3g/ntfsprogs)

function(cmfs_ntfsprog name)
  add_executable(${name} ${ARGN})
  target_link_libraries(${name} PRIVATE ntfs3g)
  target_include_directories(${name} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Vendor/ntfs-3g
    ${CMAKE_CURRENT_SOURCE_DIR}/Vendor/ntfs-3g/include/ntfs-3g
    ${NTFSPROGS_DIR})
  target_compile_definitions(${name} PRIVATE HAVE_CONFIG_H)
  target_compile_options(${name} PRIVATE -w -fno-strict-aliasing)
endfunction()

cmfs_ntfsprog(mkntfs
  ${NTFSPROGS_DIR}/mkntfs.c
  ${NTFSPROGS_DIR}/attrdef.c
  ${NTFSPROGS_DIR}/boot.c
  ${NTFSPROGS_DIR}/sd.c
  ${NTFSPROGS_DIR}/utils.c
  ${NTFSPROGS_DIR}/cluster.c)

cmfs_ntfsprog(ntfsfix
  ${NTFSPROGS_DIR}/ntfsfix.c
  ${NTFSPROGS_DIR}/utils.c
  ${NTFSPROGS_DIR}/cluster.c)

# Puts test images into the states Windows leaves behind (dirty flag, hibernation file,
# Fast Startup, unclean or cached $LogFile). See Tests/ntfs-fixture.c.
cmfs_ntfsprog(ntfs-fixture ${CMAKE_CURRENT_SOURCE_DIR}/Tests/ntfs-fixture.c)
