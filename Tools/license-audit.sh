#!/bin/bash
# Prints the licence each vendored and core source file states in its header, one line per file.
# Output: "<licence> <path>". Files without a header fall under their project's COPYING/LICENSE.
cd "$(dirname "$0")/.." || exit 1
for f in Vendor/ntfs-3g/libntfs-3g/*.c Vendor/ntfs-3g/include/ntfs-3g/*.h Vendor/ntfs-3g/ntfsprogs/* \
         Vendor/lwext4/src/*.c Vendor/lwext4/src/*.inc Vendor/lwext4/include/*.h Vendor/lwext4/include/misc/*.h \
         Vendor/lwext4/include/generated/*.h Core/src/* Core/include/*.h Extension/*.swift Tools/*.c Tests/*.c; do
  [ -f "$f" ] || continue
  h=$(head -60 "$f" | tr '\n' ' ')
  if echo "$h" | grep -q "General Public License"; then
    if echo "$h" | grep -qi "Lesser General\|Library General"; then l="LGPL"
    elif echo "$h" | grep -q "at your option"; then l="GPL-2.0-or-later"
    else l="GPL-2.0-only"; fi
  elif echo "$h" | grep -q "Redistribution and use"; then l="BSD-3-Clause"
  elif echo "$h" | grep -q "GPL-2.0-or-later"; then l="GPL-2.0-or-later"
  else
    case "$f" in
      Vendor/ntfs-3g/*) l="no-header(ntfs-3g COPYING: GPL-2.0-or-later)" ;;
      Vendor/lwext4/*) l="no-header(lwext4 LICENSE: GPL-2.0)" ;;
      *) l="no-header(FSModule LICENSE: GPL-2.0-or-later)" ;;
    esac
  fi
  echo "$l $f"
done
