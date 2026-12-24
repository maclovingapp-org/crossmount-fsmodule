/*
 * config.h - hand-written configuration of the vendored ntfs-3g 2026.12.17 for macOS 26+ on
 * Apple silicon (arm64). There is no autotools run in Crossmount: this file replaces the
 * config.h that ./configure would generate. Every value was checked against the macOS SDK.
 *
 * Deliberately off:
 *   ENABLE_NFCONV     the CoreFoundation NFC/NFD conversion. The FSKit layer normalises
 *                     names itself; the library must store exactly what it is given.
 *   ENABLE_CRYPTO     ntfsdecrypt only (not vendored).
 *   ENABLE_UUID       mkntfs then makes a random GUID-less volume, fine for test images.
 *   ENABLE_HD         libhd geometry (Linux only).
 *   POSIXACLS         Windows ACLs are not mapped to POSIX ACLs; ownership is ignored.
 *   HAVE_SETXATTR     only used by the FUSE driver, which is not built.
 *   HAVE_MNTENT_H     no /etc/mtab on macOS.
 *
 * GPL-2.0-or-later, like ntfs-3g.
 */
#ifndef CROSSMOUNT_NTFS3G_CONFIG_H
#define CROSSMOUNT_NTFS3G_CONFIG_H

#define PACKAGE "ntfs-3g"
#define PACKAGE_NAME "ntfs-3g"
#define PACKAGE_VERSION "2026.12.17"
#define PACKAGE_STRING "ntfs-3g 2026.12.17"
#define PACKAGE_TARNAME "ntfs-3g"
#define PACKAGE_BUGREPORT "ntfs-3g-devel@lists.sf.net"
#define PACKAGE_URL ""
#define VERSION "2026.12.17"

/* Headers present in the macOS SDK. */
#define STDC_HEADERS 1
#define HAVE_CTYPE_H 1
#define HAVE_ERRNO_H 1
#define HAVE_FCNTL_H 1
#define HAVE_GETOPT_H 1
#define HAVE_INTTYPES_H 1
#define HAVE_LIBGEN_H 1
#define HAVE_LIMITS_H 1
#define HAVE_LOCALE_H 1
#define HAVE_MACHINE_ENDIAN_H 1
#define HAVE_PWD_H 1
#define HAVE_REGEX_H 1
#define HAVE_STDARG_H 1
#define HAVE_STDDEF_H 1
#define HAVE_STDINT_H 1
#define HAVE_STDIO_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRINGS_H 1
#define HAVE_STRING_H 1
#define HAVE_SYSLOG_H 1
#define HAVE_SYS_DISK_H 1
#define HAVE_SYS_IOCTL_H 1
#define HAVE_SYS_MOUNT_H 1
#define HAVE_SYS_PARAM_H 1
#define HAVE_SYS_STATVFS_H 1
#define HAVE_SYS_STAT_H 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_TIME_H 1
#define HAVE_UNISTD_H 1
#define HAVE_UTIME_H 1
#define HAVE_WCHAR_H 1

/* Functions present in libSystem. */
#define HAVE_ATEXIT 1
#define HAVE_BASENAME 1
#define HAVE_CLOCK_GETTIME 1
#define HAVE_DAEMON 1
#define HAVE_DUP2 1
#define HAVE_FFS 1
#define HAVE_FORK 1
#define HAVE_GETOPT_LONG 1
#define HAVE_GETTIMEOFDAY 1
#define HAVE_MBRTOWC 1
#define HAVE_MBSINIT 1
#define HAVE_MEMCPY 1
#define HAVE_MEMMOVE 1
#define HAVE_MEMSET 1
#define HAVE_RANDOM 1
#define HAVE_REALPATH 1
#define HAVE_REGCOMP 1
#define HAVE_SETLOCALE 1
#define HAVE_SNPRINTF 1
#define HAVE_STRCASECMP 1
#define HAVE_STRCHR 1
#define HAVE_STRDUP 1
#define HAVE_STRERROR 1
#define HAVE_STRNLEN 1
#define HAVE_STRSEP 1
#define HAVE_STRTOL 1
#define HAVE_STRTOUL 1
#define HAVE_SYSCONF 1
#define HAVE_UTIME 1
#define HAVE_UTIMENSAT 1
#define HAVE_VPRINTF 1

/* struct stat on Darwin. */
#define HAVE_STRUCT_STAT_ST_BLOCKS 1
#define HAVE_STRUCT_STAT_ST_RDEV 1
#define HAVE_STRUCT_STAT_ST_ATIMESPEC 1

/* arm64 is little-endian. */
#define WORDS_LITTLEENDIAN 1

/* Reparse plugins are a FUSE-driver feature (dlopen); the library does not need them. */
#define DISABLE_PLUGINS 1

/* Extended attribute mappings of system xattrs; harmless in the library. */
#define XATTR_MAPPINGS 1

/* Don't update /etc/mtab (there is none). */
#define IGNORE_MTAB 1

/* 64-bit off_t is the default on Darwin; keep the define for completeness. */
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif

#endif /* CROSSMOUNT_NTFS3G_CONFIG_H */
