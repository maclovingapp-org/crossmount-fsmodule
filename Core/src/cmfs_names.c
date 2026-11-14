/*
 * cmfs_names.c - Windows-safe names for NTFS: UTF-8 <-> UTF-16 with the Services for
 * Macintosh (SFM) private-use mapping.
 *
 * Copyright (c) 2026 Macloving. GPL-2.0-or-later, see FSModule/LICENSE.
 *
 * The mapping table (the one Windows' Services for Macintosh, Apple's SMB client and Samba's
 * vfs_fruit "private" encoding all use):
 *
 *     0x01-0x1F          U+F001-U+F01F   (control characters)
 *     "  (0x22)          U+F020
 *     *  (0x2A)          U+F021
 *     :  (0x3A)          U+F022          (see below)
 *     <  (0x3C)          U+F023
 *     >  (0x3E)          U+F024
 *     ?  (0x3F)          U+F025
 *     \  (0x5C)          U+F026
 *     |  (0x7C)          U+F027
 *     trailing space     U+F028          (only as the last character)
 *     trailing period    U+F029          (only as the last character)
 *
 * '/' never reaches a backend (it separates POSIX path components and the common layer
 * rejects it). What Finder shows as '/' is ':' in a POSIX name, and SFM maps ':' to U+F022,
 * so a Finder name "a/b" appears on Windows as "a" U+F022 "b", exactly as it would on an SMB
 * share. Windows shows the private-use characters as boxes or look-alike glyphs; macOS gets
 * the original characters back.
 *
 * On the way out the mapping is reversed: U+F001-U+F027 always, U+F028 and U+F029 only as the
 * last character (so a name that ends in them round-trips; in the middle of a name they are
 * left alone, as SFM does). A name stored with a literal forbidden character (only possible
 * when another POSIX tool such as Linux ntfs-3g wrote it) is shown as is; the NTFS backend
 * finds such names by trying the unmapped spelling when the mapped one does not exist.
 *
 * Unpaired UTF-16 surrogates (invalid, but NTFS allows them) are shown as U+FFFD; such a name
 * can be listed but not looked up by that spelling.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "cmfs_internal.h"

#define NTFS_NAME_MAX 255 /* UTF-16 code units */

/* Flags for cmfs_ntfs_name_encode (declared in cmfs_ntfs.c, which is its only caller). */
#define CMFS_NM_SFM      0x1 /* map forbidden characters to the SFM private-use range */
#define CMFS_NM_TRAILING 0x2 /* map a trailing space or period */
#define CMFS_NM_RESERVED 0x4 /* refuse reserved Windows device names */
#define CMFS_NM_NOLIMIT  0x8 /* no 255-unit limit (symlink targets) */

int cmfs_ntfs_name_encode(const char *utf8, size_t len, int flags, uint16_t **out_utf16, int *out_len);
int cmfs_ntfs_name_decode(const uint16_t *utf16, int len, int flags, char *out, size_t outsize, size_t *outlen);

static uint16_t sfm_map_ascii(uint32_t c) {
    if (c >= 0x01 && c <= 0x1f) return (uint16_t)(0xf000 + c);
    switch (c) {
    case '"': return 0xf020;
    case '*': return 0xf021;
    case ':': return 0xf022;
    case '<': return 0xf023;
    case '>': return 0xf024;
    case '?': return 0xf025;
    case '\\': return 0xf026;
    case '|': return 0xf027;
    default: return 0;
    }
}

static uint32_t sfm_unmap(uint16_t u, int last) {
    if (u >= 0xf001 && u <= 0xf01f) return u - 0xf000;
    switch (u) {
    case 0xf020: return '"';
    case 0xf021: return '*';
    case 0xf022: return ':';
    case 0xf023: return '<';
    case 0xf024: return '>';
    case 0xf025: return '?';
    case 0xf026: return '\\';
    case 0xf027: return '|';
    case 0xf028: return last ? ' ' : u;
    case 0xf029: return last ? '.' : u;
    default: return u;
    }
}

/* Decodes one UTF-8 sequence. Returns its length, or -1 if it is not valid UTF-8
 * (overlong forms, surrogates and values above U+10FFFF are invalid). */
static int utf8_next(const unsigned char *s, size_t avail, uint32_t *cp) {
    unsigned char c = s[0];
    if (c < 0x80) { *cp = c; return 1; }
    int n;
    uint32_t v, min;
    if ((c & 0xe0) == 0xc0) { n = 2; v = c & 0x1f; min = 0x80; }
    else if ((c & 0xf0) == 0xe0) { n = 3; v = c & 0x0f; min = 0x800; }
    else if ((c & 0xf8) == 0xf0) { n = 4; v = c & 0x07; min = 0x10000; }
    else return -1;
    if ((size_t)n > avail) return -1;
    for (int i = 1; i < n; i++) {
        if ((s[i] & 0xc0) != 0x80) return -1;
        v = (v << 6) | (s[i] & 0x3f);
    }
    if (v < min || v > 0x10ffff || (v >= 0xd800 && v <= 0xdfff)) return -1;
    *cp = v;
    return n;
}

static int is_reserved_base(const uint16_t *u, int n) {
    /* n is the length of the part before the first '.', already upper-cased (ASCII). */
    static const char *const three[] = { "CON", "PRN", "AUX", "NUL" };
    char b[5];
    if (n < 3 || n > 4) return 0;
    for (int i = 0; i < n; i++) {
        if (u[i] > 0x7f) return 0;
        char c = (char)u[i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        b[i] = c;
    }
    b[n] = 0;
    if (n == 3) {
        for (size_t i = 0; i < sizeof three / sizeof three[0]; i++)
            if (!strcmp(b, three[i])) return 1;
        return 0;
    }
    if ((!strncmp(b, "COM", 3) || !strncmp(b, "LPT", 3)) && b[3] >= '1' && b[3] <= '9') return 1;
    return 0;
}

int cmfs_name_is_reserved_windows(const uint16_t *utf16, int len) {
    int base = 0;
    while (base < len && utf16[base] != '.') base++;
    /* Windows also ignores trailing spaces before the extension ("CON .txt"). */
    int b = base;
    while (b > 0 && utf16[b - 1] == ' ') b--;
    return is_reserved_base(utf16, b);
}

int cmfs_ntfs_name_encode(const char *utf8, size_t len, int flags, uint16_t **out_utf16, int *out_len) {
    *out_utf16 = NULL;
    *out_len = 0;
    if (len == 0) return -EINVAL;
    /* Every UTF-8 byte yields at most one UTF-16 unit. */
    uint16_t *u = malloc((len + 1) * sizeof *u);
    if (!u) return -ENOMEM;
    const unsigned char *s = (const unsigned char *)utf8;
    size_t i = 0;
    int n = 0;
    while (i < len) {
        uint32_t cp;
        int k = utf8_next(s + i, len - i, &cp);
        if (k < 0 || cp == 0) { free(u); return -EINVAL; }
        i += (size_t)k;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            u[n++] = (uint16_t)(0xd800 + (cp >> 10));
            u[n++] = (uint16_t)(0xdc00 + (cp & 0x3ff));
        } else {
            uint16_t m = (flags & CMFS_NM_SFM) && cp < 0x80 ? sfm_map_ascii(cp) : 0;
            u[n++] = m ? m : (uint16_t)cp;
        }
    }
    if (flags & CMFS_NM_TRAILING) {
        if (u[n - 1] == ' ') u[n - 1] = 0xf028;
        else if (u[n - 1] == '.') u[n - 1] = 0xf029;
    }
    if (!(flags & CMFS_NM_NOLIMIT) && n > NTFS_NAME_MAX) { free(u); return -ENAMETOOLONG; }
    if ((flags & CMFS_NM_RESERVED) && cmfs_name_is_reserved_windows(u, n)) { free(u); return -EINVAL; }
    *out_utf16 = u;
    *out_len = n;
    return 0;
}

int cmfs_name_to_ntfs(const char *utf8, size_t len, uint16_t **out_utf16, int *out_len) {
    return cmfs_ntfs_name_encode(utf8, len, CMFS_NM_SFM | CMFS_NM_TRAILING | CMFS_NM_RESERVED,
                                 out_utf16, out_len);
}

static int put_utf8(char *out, size_t outsize, size_t *pos, uint32_t cp) {
    unsigned char b[4];
    int k;
    if (cp < 0x80) { b[0] = (unsigned char)cp; k = 1; }
    else if (cp < 0x800) { b[0] = (unsigned char)(0xc0 | (cp >> 6)); b[1] = (unsigned char)(0x80 | (cp & 0x3f)); k = 2; }
    else if (cp < 0x10000) {
        b[0] = (unsigned char)(0xe0 | (cp >> 12));
        b[1] = (unsigned char)(0x80 | ((cp >> 6) & 0x3f));
        b[2] = (unsigned char)(0x80 | (cp & 0x3f));
        k = 3;
    } else {
        b[0] = (unsigned char)(0xf0 | (cp >> 18));
        b[1] = (unsigned char)(0x80 | ((cp >> 12) & 0x3f));
        b[2] = (unsigned char)(0x80 | ((cp >> 6) & 0x3f));
        b[3] = (unsigned char)(0x80 | (cp & 0x3f));
        k = 4;
    }
    if (*pos + (size_t)k + 1 > outsize) return -ERANGE; /* keep room for the NUL */
    memcpy(out + *pos, b, (size_t)k);
    *pos += (size_t)k;
    return 0;
}

int cmfs_ntfs_name_decode(const uint16_t *utf16, int len, int flags, char *out, size_t outsize, size_t *outlen) {
    size_t pos = 0;
    if (outlen) *outlen = 0;
    if (outsize == 0) return -ERANGE;
    for (int i = 0; i < len; i++) {
        uint32_t cp = utf16[i];
        if (cp >= 0xd800 && cp <= 0xdbff && i + 1 < len && utf16[i + 1] >= 0xdc00 && utf16[i + 1] <= 0xdfff) {
            cp = 0x10000 + ((cp - 0xd800) << 10) + (utf16[i + 1] - 0xdc00u);
            i++;
        } else if (cp >= 0xd800 && cp <= 0xdfff) {
            cp = 0xfffd;
        } else if (cp == 0) {
            cp = 0xfffd;
        } else if (flags & CMFS_NM_SFM) {
            cp = sfm_unmap((uint16_t)cp, i == len - 1);
        }
        int rc = put_utf8(out, outsize, &pos, cp);
        if (rc) return rc;
    }
    out[pos] = 0;
    if (outlen) *outlen = pos;
    return 0;
}

int cmfs_name_from_ntfs(const uint16_t *utf16, int len, char *out, size_t outsize, size_t *outlen) {
    return cmfs_ntfs_name_decode(utf16, len, CMFS_NM_SFM, out, outsize, outlen);
}
