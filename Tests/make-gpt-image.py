#!/usr/bin/env python3
"""Wraps a file system image in a GPT disk image with one partition, so macOS sees a partitioned
disk with the right partition type (as a real USB disk would), for tests with hdiutil.

usage: make-gpt-image.py OUT.img FS.img (ntfs|linux) [NAME]
The partition starts at 1 MiB. Test tool only; never point it at a device.
"""
import os, struct, sys, uuid, zlib

TYPES = {
    "ntfs": uuid.UUID("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7"),   # Microsoft basic data
    "linux": uuid.UUID("0FC63DAF-8483-4772-8E79-3D69D8477DE4"),  # Linux filesystem
}

def main():
    out, fs, kind = sys.argv[1], sys.argv[2], sys.argv[3]
    name = sys.argv[4] if len(sys.argv) > 4 else kind
    if out.startswith("/dev/"):
        sys.exit("refusing to write to a device")
    fs_size = os.path.getsize(fs)
    start_lba = 2048
    part_sectors = (fs_size + 511) // 512
    total = start_lba + part_sectors + 2048
    with open(out, "wb") as f:
        f.truncate(total * 512)
        # Protective MBR
        mbr = bytearray(512)
        mbr[446:462] = struct.pack("<BBBBBBBBII", 0, 0, 2, 0, 0xEE, 0xFF, 0xFF, 0xFF, 1, min(total - 1, 0xFFFFFFFF))
        mbr[510:512] = b"\x55\xaa"
        f.seek(0); f.write(mbr)
        entry = bytearray(128)
        entry[0:16] = TYPES[kind].bytes_le
        entry[16:32] = uuid.uuid4().bytes_le
        entry[32:40] = struct.pack("<Q", start_lba)
        entry[40:48] = struct.pack("<Q", start_lba + part_sectors - 1)
        entry[56:56 + 72] = name.encode("utf-16-le")[:72].ljust(72, b"\0")
        entries = bytes(entry) + bytes(128 * 127)
        entries_crc = zlib.crc32(entries) & 0xFFFFFFFF
        disk_guid = uuid.uuid4().bytes_le
        def header(my_lba, alt_lba, entries_lba):
            h = bytearray(struct.pack("<8sIIIIQQQQ16sQIII", b"EFI PART", 0x00010000, 92, 0, 0, my_lba, alt_lba,
                                      34, total - 34, disk_guid, entries_lba, 128, 128, entries_crc))
            crc = zlib.crc32(bytes(h)) & 0xFFFFFFFF
            h[16:20] = struct.pack("<I", crc)
            return bytes(h).ljust(512, b"\0")
        f.seek(512); f.write(header(1, total - 1, 2))
        f.seek(1024); f.write(entries)
        f.seek((total - 33) * 512); f.write(entries)
        f.seek((total - 1) * 512); f.write(header(total - 1, 1, total - 33))
        with open(fs, "rb") as src:
            f.seek(start_lba * 512)
            while True:
                chunk = src.read(1 << 20)
                if not chunk:
                    break
                f.write(chunk)

main()
