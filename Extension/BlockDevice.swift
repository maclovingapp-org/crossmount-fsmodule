// BlockDevice.swift - the bridge from an FSKit block device resource to the C core's device.
//
// Copyright (c) 2026 Macloving. GPL-2.0-or-later, see FSModule/LICENSE.

import CMFS
import FSKit
import Foundation

/// Owns a `cmfs_device` whose callbacks read and write the FSKit resource directly (no
/// kernel buffer cache: the core's libraries keep their own caches, and Apple warns against
/// mixing direct and metadata I/O on the same range).
final class BlockDevice: @unchecked Sendable {
    let resource: FSBlockDeviceResource
    /// Stable storage handed to C. Lives as long as this object.
    let device: UnsafeMutablePointer<cmfs_device>

    init(resource: FSBlockDeviceResource, allowWrites: Bool) {
        self.resource = resource
        device = .allocate(capacity: 1)
        device.initialize(to: cmfs_device())
        let sector = resource.blockSize > 0 ? resource.blockSize : 512
        device.pointee.size_bytes = resource.blockSize * resource.blockCount
        device.pointee.sector_size = UInt32(truncatingIfNeeded: sector)
        device.pointee.writable = (allowWrites && resource.isWritable) ? 1 : 0
        device.pointee.ctx = Unmanaged.passUnretained(self).toOpaque()
        device.pointee.read = { ctx, offset, buffer, length in
            guard let ctx, let buffer else { return -EFAULT }
            return Unmanaged<BlockDevice>.fromOpaque(ctx).takeUnretainedValue()
                .read(offset: offset, into: buffer, length: length)
        }
        device.pointee.write = { ctx, offset, buffer, length in
            guard let ctx, let buffer else { return -EFAULT }
            return Unmanaged<BlockDevice>.fromOpaque(ctx).takeUnretainedValue()
                .write(offset: offset, from: buffer, length: length)
        }
        device.pointee.flush = { ctx in
            guard let ctx else { return -EFAULT }
            return Unmanaged<BlockDevice>.fromOpaque(ctx).takeUnretainedValue().flush()
        }
    }

    deinit {
        device.deinitialize(count: 1)
        device.deallocate()
    }

    private func read(offset: UInt64, into buffer: UnsafeMutableRawPointer, length: Int) -> Int32 {
        var done = 0
        while done < length {
            let chunk = UnsafeMutableRawBufferPointer(start: buffer + done, count: length - done)
            do {
                let n = try resource.read(into: chunk, startingAt: off_t(offset) + off_t(done), length: length - done)
                if n <= 0 { return -EIO }
                done += n
            } catch {
                return -Self.errno(of: error)
            }
        }
        return 0
    }

    private func write(offset: UInt64, from buffer: UnsafeRawPointer, length: Int) -> Int32 {
        var done = 0
        while done < length {
            let chunk = UnsafeRawBufferPointer(start: buffer + done, count: length - done)
            do {
                let n = try resource.write(from: chunk, startingAt: off_t(offset) + off_t(done), length: length - done)
                if n <= 0 { return -EIO }
                done += n
            } catch {
                return -Self.errno(of: error)
            }
        }
        return 0
    }

    private func flush() -> Int32 {
        do {
            try resource.metadataFlush()
            return 0
        } catch {
            return -Self.errno(of: error)
        }
    }

    static func errno(of error: any Error) -> Int32 {
        let ns = error as NSError
        if ns.domain == NSPOSIXErrorDomain { return Int32(ns.code) }
        return EIO
    }
}

/// Converts a negative errno from the core into the error FSKit expects.
func fsError(_ rc: Int32) -> NSError {
    fs_errorForPOSIXError(rc < 0 ? -rc : rc) as NSError
}
