# Patches to the vendored ntfs-3g 2026.12.17

The sources under `libntfs-3g/`, `include/ntfs-3g/` and `ntfsprogs/` are upstream
tuxera/ntfs-3g tag 2026.12.17 (commit 54f904ce9ac2abcbc357bc67cebc9eb521f34279) except for the
changes listed here. `config.h` is not upstream: it is hand-written for macOS 26+ on arm64
(there is no autotools run) and documents its own choices.

| File | What | Why |
|------|------|-----|
| `libntfs-3g/dir.c`, `ntfs_readdir()` | When the listing starts inside the index allocation, the first index-bitmap bit tested is `bmp_pos & 7` instead of `0`. | The bitmap buffer is read from the byte that holds bit `bmp_pos`, but the loop tested bit 0 of that byte and then advanced `bmp_pos` and `bmp_buf_pos` in step, so the two stayed out of phase by `bmp_pos & 7`. Resuming a directory listing at a position in the index allocation (what FSKit does with readdir cookies; ntfs-3g's FUSE driver always lists from the start, so it never hit this) then judged block N by the bit of block N - (bmp_pos & 7), read index blocks that are not in use and failed with EIO at the end of large directories. One-line fix. |
