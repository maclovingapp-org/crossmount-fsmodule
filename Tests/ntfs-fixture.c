/*
 * ntfs-fixture - puts a freshly made NTFS test image into the states Windows leaves behind,
 * so the tests can check that Crossmount recognises them. Test-only, never shipped; it
 * opens image files through libntfs-3g's own Unix device operations.
 *
 * Copyright (c) 2026 Macloving. GPL-2.0-or-later, see FSModule/LICENSE.
 *
 *   ntfs-fixture IMAGE dirty              set the volume dirty flag ($Volume), as Windows does
 *                                         while a volume is in use or when it wants chkdsk
 *   ntfs-fixture IMAGE hibernated         create hiberfil.sys whose header says "HIBR"
 *                                         (a hibernated session; Hiberboot bit clear)
 *   ntfs-fixture IMAGE fast-startup       create hiberfil.sys with "HIBR" and the Hiberboot
 *                                         bit (byte 0x464 bit 0, LengthSelf 0x4d8) set, the
 *                                         way Fast Startup (hybrid shutdown) writes it
 *   ntfs-fixture IMAGE unclean-log        write a version 1.1 $LogFile restart page with an
 *                                         active client and without the "clean" flag
 *   ntfs-fixture IMAGE cached-log         write a version 2.0 restart page (marked clean),
 *                                         the state Windows 8+ leaves when it keeps a volume
 *                                         in its Fast Startup / hibernation cache
 *   ntfs-fixture IMAGE special            create /special (a compressed directory) holding
 *                                         compressed.txt (NTFS-compressed, 300000 bytes of
 *                                         the line "compressed line NNNNNN\n") and
 *                                         encrypted.bin (EFS attribute set, no key; its bytes
 *                                         are just 4096 x 'E')
 *   ntfs-fixture IMAGE reparse            create what Windows makes with mklink:
 *                                         /target-dir/file.txt, and in /links-win
 *                                         relsym (relative symlink ..\target-dir\file.txt),
 *                                         abssym (absolute symlink \??\C:\target-dir\file.txt),
 *                                         junction (junction to \??\C:\target-dir) and
 *                                         dedup.bin (a file with a data-deduplication
 *                                         reparse point, whose data is elsewhere)
 *
 * The helper mounts with NTFS_MNT_IGNORE_HIBERFILE so that states can be combined; that flag
 * only skips ntfs-3g's check, it never changes anything by itself. Nothing in the Crossmount
 * core ever uses it.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "types.h"
#include "layout.h"
#include "attrib.h"
#include "dir.h"
#include "inode.h"
#include "logfile.h"
#include "logging.h"
#include "mst.h"
#include "unistr.h"
#include "volume.h"

static int fail(const char *what) {
    fprintf(stderr, "ntfs-fixture: %s: %s\n", what, strerror(errno));
    return 1;
}

static int set_dirty(ntfs_volume *vol) {
    if (ntfs_volume_write_flags(vol, vol->flags | VOLUME_IS_DIRTY)) return fail("write volume flags");
    return 0;
}

static int make_hiberfile(ntfs_volume *vol, int fast) {
    ntfschar *uname = NULL;
    int ulen = ntfs_mbstoucs("hiberfil.sys", &uname);
    if (ulen < 0) return fail("name");
    ntfs_inode *root = ntfs_inode_open(vol, FILE_root);
    if (!root) return fail("open root");
    ntfs_inode *ni = ntfs_create(root, const_cpu_to_le32(0), uname, (u8)ulen, S_IFREG);
    if (!ni) return fail("create hiberfil.sys");
    ni->flags |= FILE_ATTR_HIDDEN | FILE_ATTR_SYSTEM | FILE_ATTR_ARCHIVE;
    NInoSetDirty(ni);
    NInoFileNameSetDirty(ni);
    ntfs_attr *na = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
    if (!na) return fail("open data");
    static u8 buf[65536];
    memset(buf, 0, sizeof buf);
    memcpy(buf, "HIBR", 4);
    /* PO_MEMORY_IMAGE: LengthSelf at 0x0c, PageSize at 0x18. */
    u32 len_self = 0x4d8, page = 4096;
    memcpy(buf + 0x0c, &len_self, 4);
    memcpy(buf + 0x18, &page, 4);
    if (fast) buf[0x464] |= 1; /* Hiberboot */
    for (int i = 4096; i < (int)sizeof buf; i++) buf[i] = (u8)(i * 37); /* some "memory image" */
    if (ntfs_attr_pwrite(na, 0, sizeof buf, buf) != (s64)sizeof buf) return fail("write hiberfil.sys");
    ntfs_attr_close(na);
    if (ntfs_inode_close_in_dir(ni, root)) return fail("close hiberfil.sys");
    if (ntfs_inode_close(root)) return fail("close root");
    free(uname);
    return 0;
}

static int write_restart_page(ntfs_volume *vol, int cached) {
    ntfs_inode *ni = ntfs_inode_open(vol, FILE_LogFile);
    if (!ni) return fail("open $LogFile");
    ntfs_attr *na = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
    if (!na) return fail("open $LogFile data");
    const u32 page = 4096;
    u8 *buf = calloc(1, page);
    RESTART_PAGE_HEADER *rp = (RESTART_PAGE_HEADER *)buf;
    rp->magic = magic_RSTR;
    rp->usa_ofs = cpu_to_le16(offsetof(RESTART_PAGE_HEADER, usn));
    rp->usa_count = cpu_to_le16(1 + page / NTFS_BLOCK_SIZE);
    rp->chkdsk_lsn = const_cpu_to_sle64(0);
    rp->system_page_size = cpu_to_le32(page);
    rp->log_page_size = cpu_to_le32(page);
    u16 usa_end = offsetof(RESTART_PAGE_HEADER, usn) + (1 + page / NTFS_BLOCK_SIZE) * 2;
    u16 ra_ofs = (u16)((usa_end + 7) & ~7);
    rp->restart_area_offset = cpu_to_le16(ra_ofs);
    rp->minor_ver = cached ? const_cpu_to_sle16(0) : const_cpu_to_sle16(1);
    rp->major_ver = cached ? const_cpu_to_sle16(2) : const_cpu_to_sle16(1);

    RESTART_AREA *ra = (RESTART_AREA *)(buf + ra_ofs);
    s64 fsize = na->data_size & ~(s64)(page - 1);
    int bits = 0;
    for (u64 f = (u64)fsize; f; f >>= 1) bits++;
    ra->current_lsn = cpu_to_sle64(0x100000);
    ra->log_clients = cpu_to_le16(1);
    ra->client_free_list = LOGFILE_NO_CLIENT;
    ra->client_in_use_list = cpu_to_le16(0);
    ra->flags = cached ? RESTART_VOLUME_IS_CLEAN : const_cpu_to_le16(0);
    ra->seq_number_bits = cpu_to_le32((u32)(67 - bits));
    ra->client_array_offset = cpu_to_le16(sizeof(RESTART_AREA));
    ra->restart_area_length = cpu_to_le16(sizeof(RESTART_AREA) + sizeof(LOG_CLIENT_RECORD));
    ra->file_size = cpu_to_sle64(fsize);
    ra->last_lsn_data_length = cpu_to_le32(0);
    ra->log_record_header_length = cpu_to_le16(0x30);
    ra->log_page_data_offset = cpu_to_le16(0x40);
    ra->restart_log_open_count = cpu_to_le32(1);

    LOG_CLIENT_RECORD *cr = (LOG_CLIENT_RECORD *)((u8 *)ra + sizeof(RESTART_AREA));
    cr->oldest_lsn = cpu_to_sle64(0x100000);
    cr->client_restart_lsn = cpu_to_sle64(0x100000);
    cr->prev_client = LOGFILE_NO_CLIENT;
    cr->next_client = LOGFILE_NO_CLIENT;
    cr->seq_number = cpu_to_le16(1);
    cr->client_name_length = cpu_to_le32(8);
    cr->client_name[0] = const_cpu_to_le16('N');
    cr->client_name[1] = const_cpu_to_le16('T');
    cr->client_name[2] = const_cpu_to_le16('F');
    cr->client_name[3] = const_cpu_to_le16('S');

    if (ntfs_mst_pre_write_fixup((NTFS_RECORD *)buf, page)) return fail("fixup");
    /* Both restart pages (offsets 0 and system_page_size), like Windows. */
    for (s64 pos = 0; pos <= page; pos += page)
        if (ntfs_attr_pwrite(na, pos, page, buf) != page) return fail("write restart page");
    free(buf);
    ntfs_attr_close(na);
    if (ntfs_inode_close(ni)) return fail("close $LogFile");
    return 0;
}

static ntfs_inode *create_in(ntfs_inode *dir, const char *name, mode_t type) {
    ntfschar *u = NULL;
    int ulen = ntfs_mbstoucs(name, &u);
    if (ulen < 0) return NULL;
    ntfs_inode *ni = ntfs_create(dir, const_cpu_to_le32(0), u, (u8)ulen, type);
    free(u);
    return ni;
}

static int write_all(ntfs_inode *ni, const u8 *data, s64 len) {
    ntfs_attr *na = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
    if (!na) return fail("open data");
    s64 done = 0;
    while (done < len) {
        s64 n = ntfs_attr_pwrite(na, done, len - done, data + done);
        if (n <= 0) return fail("write");
        done += n;
    }
    if (ntfs_attr_pclose(na)) return fail("pclose");
    ntfs_attr_close(na);
    return 0;
}

static int make_special(ntfs_volume *vol) {
    ntfs_inode *root = ntfs_inode_open(vol, FILE_root);
    if (!root) return fail("open root");
    ntfs_inode *dir = create_in(root, "special", S_IFDIR);
    if (!dir) return fail("create special");
    dir->flags |= FILE_ATTR_COMPRESSED;
    NInoSetDirty(dir);
    NInoFileNameSetDirty(dir);
    NVolSetCompression(vol);
    ntfs_inode *ni = create_in(dir, "compressed.txt", S_IFREG);
    if (!ni) return fail("create compressed.txt");
    if (!(ni->flags & FILE_ATTR_COMPRESSED)) { errno = EINVAL; return fail("file did not inherit compression"); }
    const s64 n = 300000;
    u8 *buf = malloc((size_t)n);
    for (s64 i = 0; i < n; i += 23) {
        char line[32];
        snprintf(line, sizeof line, "compressed line %06lld\n", (long long)(i / 23));
        memcpy(buf + i, line, (size_t)(n - i < 23 ? n - i : 23));
    }
    if (write_all(ni, buf, n)) return 1;
    free(buf);
    if (ntfs_inode_close_in_dir(ni, dir)) return fail("close compressed.txt");
    NVolClearCompression(vol);
    ni = create_in(dir, "encrypted.bin", S_IFREG);
    if (!ni) return fail("create encrypted.bin");
    u8 e[4096];
    memset(e, 'E', sizeof e);
    if (write_all(ni, e, sizeof e)) return 1;
    ni->flags |= FILE_ATTR_ENCRYPTED;
    NInoSetDirty(ni);
    NInoFileNameSetDirty(ni);
    if (ntfs_inode_close_in_dir(ni, dir)) return fail("close encrypted.bin");
    if (ntfs_inode_close_in_dir(dir, root)) return fail("close special");
    if (ntfs_inode_close(root)) return fail("close root");
    return 0;
}

#include "reparse.h"

/* Builds a symlink or junction reparse point. tag: IO_REPARSE_TAG_SYMLINK or _MOUNT_POINT. */
static size_t build_reparse(u8 *out, le32 tag, const char *subst, const char *print, int symflags) {
    ntfschar *us = NULL, *up = NULL;
    int ls = ntfs_mbstoucs(subst, &us), lp = ntfs_mbstoucs(print, &up);
    size_t hdr = tag == IO_REPARSE_TAG_SYMLINK ? 12 : 8;
    size_t data = hdr + (size_t)(ls + lp) * 2;
    REPARSE_POINT *rp = (REPARSE_POINT *)out;
    rp->reparse_tag = tag;
    rp->reparse_data_length = cpu_to_le16((u16)data);
    rp->reserved = const_cpu_to_le16(0);
    u8 *d = out + sizeof(REPARSE_POINT);
    le16 v;
    v = cpu_to_le16(0); memcpy(d + 0, &v, 2);                      /* subst_name_offset */
    v = cpu_to_le16((u16)(ls * 2)); memcpy(d + 2, &v, 2);          /* subst_name_length */
    v = cpu_to_le16((u16)(ls * 2)); memcpy(d + 4, &v, 2);          /* print_name_offset */
    v = cpu_to_le16((u16)(lp * 2)); memcpy(d + 6, &v, 2);          /* print_name_length */
    if (tag == IO_REPARSE_TAG_SYMLINK) { le32 f = cpu_to_le32((u32)symflags); memcpy(d + 8, &f, 4); }
    memcpy(d + hdr, us, (size_t)ls * 2);
    memcpy(d + hdr + (size_t)ls * 2, up, (size_t)lp * 2);
    free(us);
    free(up);
    return sizeof(REPARSE_POINT) + data;
}

static int add_reparse(ntfs_inode *dir, const char *name, mode_t type, const u8 *rp, size_t len) {
    ntfs_inode *ni = create_in(dir, name, type);
    if (!ni) return fail("create reparse item");
    if (ntfs_set_ntfs_reparse_data(ni, (const char *)rp, len, 0)) return fail("set reparse data");
    if (ntfs_inode_close_in_dir(ni, dir)) return fail("close reparse item");
    return 0;
}

static int make_reparse(ntfs_volume *vol) {
    ntfs_inode *root = ntfs_inode_open(vol, FILE_root);
    if (!root) return fail("open root");
    ntfs_inode *td = create_in(root, "target-dir", S_IFDIR);
    if (!td) return fail("create target-dir");
    ntfs_inode *f = create_in(td, "file.txt", S_IFREG);
    if (!f) return fail("create file.txt");
    if (write_all(f, (const u8 *)"target\n", 7)) return 1;
    if (ntfs_inode_close_in_dir(f, td)) return fail("close file.txt");
    if (ntfs_inode_close_in_dir(td, root)) return fail("close target-dir");
    ntfs_inode *lw = create_in(root, "links-win", S_IFDIR);
    if (!lw) return fail("create links-win");
    u8 buf[1024];
    size_t n;
    n = build_reparse(buf, IO_REPARSE_TAG_SYMLINK, "..\\target-dir\\file.txt", "..\\target-dir\\file.txt", 1);
    if (add_reparse(lw, "relsym", S_IFREG, buf, n)) return 1;
    n = build_reparse(buf, IO_REPARSE_TAG_SYMLINK, "\\??\\C:\\target-dir\\file.txt", "C:\\target-dir\\file.txt", 0);
    if (add_reparse(lw, "abssym", S_IFREG, buf, n)) return 1;
    n = build_reparse(buf, IO_REPARSE_TAG_MOUNT_POINT, "\\??\\C:\\target-dir", "C:\\target-dir", 0);
    if (add_reparse(lw, "junction", S_IFDIR, buf, n)) return 1;
    REPARSE_POINT *rp = (REPARSE_POINT *)buf;
    memset(buf, 0, 64);
    rp->reparse_tag = IO_REPARSE_TAG_DEDUP;
    rp->reparse_data_length = cpu_to_le16(16);
    ntfs_inode *dd = create_in(lw, "dedup.bin", S_IFREG);
    if (!dd) return fail("create dedup.bin");
    u8 zeros[4096] = { 0 };
    if (write_all(dd, zeros, sizeof zeros)) return 1;
    if (ntfs_set_ntfs_reparse_data(dd, (const char *)buf, sizeof(REPARSE_POINT) + 16, 0)) return fail("set dedup reparse");
    if (ntfs_inode_close_in_dir(dd, lw)) return fail("close dedup.bin");
    if (ntfs_inode_close_in_dir(lw, root)) return fail("close links-win");
    if (ntfs_inode_close(root)) return fail("close root");
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: ntfs-fixture IMAGE dirty|hibernated|fast-startup|unclean-log|cached-log|special|reparse\n");
        return 2;
    }
    ntfs_log_set_handler(ntfs_log_handler_stderr);
    ntfs_log_clear_levels(NTFS_LOG_LEVEL_INFO | NTFS_LOG_LEVEL_QUIET | NTFS_LOG_LEVEL_PROGRESS);
    const char *op = argv[2];
    /* An unclean journal is refused by ntfs-3g for writing, so states are applied in the
     * order hiberfile -> journal -> dirty, each with its own mount. */
    ntfs_volume *vol = ntfs_mount(argv[1], NTFS_MNT_IGNORE_HIBERFILE);
    if (!vol) return fail("mount");
    int rc;
    if (!strcmp(op, "dirty")) rc = set_dirty(vol);
    else if (!strcmp(op, "hibernated")) rc = make_hiberfile(vol, 0);
    else if (!strcmp(op, "fast-startup")) rc = make_hiberfile(vol, 1);
    else if (!strcmp(op, "unclean-log")) rc = write_restart_page(vol, 0);
    else if (!strcmp(op, "cached-log")) rc = write_restart_page(vol, 1);
    else if (!strcmp(op, "special")) rc = make_special(vol);
    else if (!strcmp(op, "reparse")) rc = make_reparse(vol);
    else { fprintf(stderr, "ntfs-fixture: unknown state %s\n", op); rc = 2; }
    if (ntfs_umount(vol, FALSE)) return fail("unmount");
    return rc;
}
