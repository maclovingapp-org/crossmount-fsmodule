// CrossmountFileSystem.swift - the FSKit unary file system: probe, load, unload, check.
//
// Copyright (c) 2026 Macloving. GPL-2.0-or-later, see FSModule/LICENSE.

import CMFS
import ExtensionFoundation
import FSKit
import Foundation
import os

@main
struct CrossmountFSExtension: UnaryFileSystemExtension {
    let fileSystem = CrossmountFileSystem()
}

let moduleLog = Logger(subsystem: "com.macloving.crossmount.filesystem", category: "module")

/// One file system module for NTFS and ext2/3/4. The core decides which library serves a
/// resource after reading its boot sector or superblock.
final class CrossmountFileSystem: FSUnaryFileSystem, FSUnaryFileSystemOperations,
    FSManageableResourceMaintenanceOperations, @unchecked Sendable
{
    private let lock = NSLock()
    private var volumes: [String: CrossmountVolume] = [:]  // keyed by BSD name

    // MARK: Probe

    func probeResource(resource: FSResource, replyHandler reply: @escaping (FSProbeResult?, (any Error)?) -> Void) {
        guard let block = resource as? FSBlockDeviceResource else {
            reply(.notRecognized, nil)
            return
        }
        let device = BlockDevice(resource: block, allowWrites: false)
        var info = cmfs_probe_info()
        let rc = cmfs_probe(device.device, &info)
        guard rc == 0 else {
            reply(.notRecognized, nil)
            return
        }
        let format = info.format
        let label = withUnsafeBytes(of: info.label) { String(decoding: $0.prefix { $0 != 0 }, as: UTF8.self) }
        let uuidText = withUnsafeBytes(of: info.uuid) { String(decoding: $0.prefix { $0 != 0 }, as: UTF8.self) }
        let container = FSContainerIdentifier(uuid: VolumeIdentity.uuid(for: uuidText, format: format))
        moduleLog.info("Probe: \(String(cString: cmfs_format_name(format)), privacy: .public)")
        switch format {
        case CMFS_FMT_BITLOCKER, CMFS_FMT_LUKS:
            // Recognised so the app can explain it, but never mounted.
            reply(.recognized(name: label, containerID: container), nil)
        default:
            reply(.usable(name: label, containerID: container), nil)
        }
    }

    // MARK: Load

    func loadResource(resource: FSResource, options: FSTaskOptions,
                      replyHandler reply: @escaping (FSVolume?, (any Error)?) -> Void)
    {
        guard let block = resource as? FSBlockDeviceResource else {
            reply(nil, fs_errorForPOSIXError(EINVAL))
            return
        }
        let device = BlockDevice(resource: block, allowWrites: true)
        var info = cmfs_probe_info()
        guard cmfs_probe(device.device, &info) == 0 else {
            containerStatus = .notReady(status: fs_errorForPOSIXError(EINVAL))
            reply(nil, fs_errorForPOSIXError(EINVAL))
            return
        }
        let uuidText = withUnsafeBytes(of: info.uuid) { String(decoding: $0.prefix { $0 != 0 }, as: UTF8.self) }
        let label = withUnsafeBytes(of: info.label) { String(decoding: $0.prefix { $0 != 0 }, as: UTF8.self) }
        let identity = VolumeIdentity(uuidText: uuidText, format: info.format)
        // Loading only attaches the device. The volume is mounted by the core in `activate`,
        // which gets the mount options (read-only or read-write); checks run without mounting.
        let volume = CrossmountVolume(device: device, identity: identity, label: label, format: info.format,
                                      loadOptions: options.taskOptions)
        lock.withLock { volumes[block.bsdName] = volume }
        containerStatus = .ready
        reply(volume, nil)
    }

    func unloadResource(resource: FSResource, options: FSTaskOptions,
                        replyHandler reply: @escaping ((any Error)?) -> Void)
    {
        let name = (resource as? FSBlockDeviceResource)?.bsdName ?? ""
        let volume = lock.withLock { volumes.removeValue(forKey: name) }
        let rc = volume?.unmountCore() ?? 0
        reply(rc == 0 ? nil : fsError(rc))
    }

    func didFinishLoading() {
        moduleLog.info("Crossmount file system module loaded (\(String(cString: cmfs_version()), privacy: .public))")
    }

    // MARK: Check (fsck_fskit)

    // FSKit may ask either the file system or the loaded volume to check; both run the same
    // read-only check on the volume's device.
    func startCheck(task: FSTask, options: FSTaskOptions) throws -> Progress {
        guard let volume = lock.withLock({ volumes.values.first }) else { throw fs_errorForPOSIXError(ENODEV) }
        return try volume.startCheck(task: task, options: options)
    }

    func startFormat(task: FSTask, options: FSTaskOptions) throws -> Progress {
        // Formatting is not part of Crossmount 1.0.
        throw fs_errorForPOSIXError(ENOTSUP)
    }
}

/// The options `mount -F` passes. Crossmount asks with `-o rw` or `-r`; anything else is a
/// system mount (Disk Arbitration), which is read-only unless the person chose read-write
/// for this disk in Crossmount.
struct MountRequest {
    var readOnly = false
    var readWrite = false

    init(options: [String]) {
        var expectsOptionList = false
        for raw in options {
            if expectsOptionList {
                for item in raw.split(separator: ",") { apply(String(item)) }
                expectsOptionList = false
                continue
            }
            switch raw {
            case "-o": expectsOptionList = true
            case "-r": readOnly = true
            case "-w": readWrite = true
            default:
                if raw.hasPrefix("-o") {
                    for item in raw.dropFirst(2).split(separator: ",") { apply(String(item)) }
                } else {
                    apply(raw)
                }
            }
        }
        if readOnly { readWrite = false }
    }

    private mutating func apply(_ option: String) {
        switch option {
        case "ro", "rdonly": readOnly = true
        case "rw": readWrite = true
        default: break
        }
    }
}
