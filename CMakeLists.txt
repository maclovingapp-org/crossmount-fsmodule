# Crossmount FS core: the C side of the FSKit module (GPL-2.0-or-later, see LICENSE).
#
# Builds:
#   cmfs            the core (Core/) with both backends, as a static library
#   ntfs3g, lwext4  the vendored libraries (cmake/ntfs3g.cmake, cmake/lwext4.cmake)
#   cmfs-tool       drives the core against disk images (Tools/cmfs-tool.c)
#   mkntfs, ntfsfix test tools built from ntfsprogs (cmake/ntfsprogs.cmake); never shipped
#   libcmfs_all.a   core + both libraries in one archive, linked by the Xcode extension target
#
# Build outside the SMB drive, e.g.:
#   cmake -S FSModule -B ~/Library/Developer/Xcode/DerivedData/Crossmount-local/cmfs -DCMAKE_BUILD_TYPE=Release
#   cmake --build ~/Library/Developer/Xcode/DerivedData/Crossmount-local/cmfs -j 8
cmake_minimum_required(VERSION 3.20)
project(CrossmountFSCore C)

set(CMAKE_OSX_ARCHITECTURES arm64)
set(CMAKE_OSX_DEPLOYMENT_TARGET 26.0)
set(CMAKE_C_STANDARD 11)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

include(cmake/ntfs3g.cmake)
include(cmake/lwext4.cmake)

add_library(cmfs STATIC
  Core/src/cmfs.c
  Core/src/cmfs_names.c
  Core/src/cmfs_ntfs.c
  Core/src/cmfs_ext4.c)
target_include_directories(cmfs PUBLIC Core/include PRIVATE Core/src)
target_link_libraries(cmfs PUBLIC ntfs3g lwext4)
target_compile_options(cmfs PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare)

add_executable(cmfs-tool Tools/cmfs-tool.c)
target_link_libraries(cmfs-tool PRIVATE cmfs)

# Damages images in memory and runs the core on them (Tests/fuzz.sh). Built only when asked for.
add_executable(cmfs-fuzz EXCLUDE_FROM_ALL Tests/cmfs-fuzz.c)
target_link_libraries(cmfs-fuzz PRIVATE cmfs)

include(cmake/ntfsprogs.cmake OPTIONAL)

add_custom_command(
  OUTPUT ${CMAKE_BINARY_DIR}/libcmfs_all.a
  COMMAND libtool -static -no_warning_for_no_symbols -o ${CMAKE_BINARY_DIR}/libcmfs_all.a
          $<TARGET_FILE:cmfs> $<TARGET_FILE:ntfs3g> $<TARGET_FILE:lwext4>
  DEPENDS cmfs ntfs3g lwext4
  COMMENT "Combining the core and both libraries into libcmfs_all.a")
add_custom_target(cmfs_all ALL DEPENDS ${CMAKE_BINARY_DIR}/libcmfs_all.a)
