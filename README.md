# Crossmount file system extension

The FSKit file system module inside Crossmount: read and write NTFS, ext2, ext3 and ext4 on macOS
26 or later, without a kernel extension. Free software under the GNU General Public License,
version 2 or later (`LICENSE`).

```
Extension/        Swift FSKit module (FSUnaryFileSystem): probe, load, volume operations, check
Core/include/     cmfs.h: one inode-based C API for both formats (read it first)
Core/src/         cmfs.c (common layer, locking, aligned I/O), cmfs_ntfs.c, cmfs_names.c, cmfs_ext4.c
Vendor/ntfs-3g/   libntfs-3g 2026.12.17 (+ PATCHES.md, hand-written config.h)
Vendor/lwext4/    lwext4 58bcf89 (+ PATCHES.md, inode-based additions in src/ext4_cm_ino.inc)
Tools/            cmfs-tool (drives the core against disk images), license-audit.sh
Tests/            acceptance suites and fixture builders (images only, never a disk)
```

Build the core and tools: `cmake -S FSModule -B build/cmfs && cmake --build build/cmfs`.
Run the suites: `Tests/ntfs-acceptance.sh WORKDIR BUILDDIR`, `CMFS_TOOL=… Tests/ext-acceptance.sh WORKDIR`.
`Tests/fuzz.sh WORKDIR` damages image metadata in memory and runs the core on it with AddressSanitizer; run it after
changing the core or a vendored library.
The Swift module is built by the Xcode target `CrossmountFS` in the repository's `project.yml`.

How it works, safety rules and limits: the repository README and `docs/FSKit-notes.md`.
