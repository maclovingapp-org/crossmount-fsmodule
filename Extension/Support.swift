// Support.swift - volume identity, the status the module shares with the Crossmount app, and
// the read-only health check behind fsck_fskit.
//
// Copyright (c) 2026 Macloving. GPL-2.0-or-later, see FSModule/LICENSE.
//
// The app and the module never link each other. They share two things through macOS:
//   - the App Group container group.com.macloving.crossmount: the module writes one small JSON
//     file per volume under "VolumeStatus/", the app reads it;
//   - the App Group defaults: the app writes "autoReadWriteVolumes" (volume keys the person
//     chose to always mount read-write), the module reads it.
// Both sides document the same format (see the app's VolumeStatusReader).

import CMFS
import FSKit
import Foundation

let appGroupID = "group.com.macloving.crossmount"

struct VolumeIdentity: Sendable {
    let uuidText: String
    let format: cmfs_format
    let uuid: UUID

    init(uuidText: String, format: cmfs_format) {
        self.uuidText = uuidText
        self.format = format
        uuid = Self.uuid(for: uuidText, format: format)
    }

    /// The key the app uses for remembered choices: "ntfs-0123456789ABCDEF" or "ext4-<uuid>".
    var key: String {
        let family = format == CMFS_FMT_NTFS ? "ntfs" : "ext"
        return "\(family)-\(uuidText.uppercased())"
    }

    /// ext volumes have a real UUID. NTFS has a 64-bit serial number, which becomes the last
    /// 16 hex digits of a stable UUID.
    static func uuid(for text: String, format: cmfs_format) -> UUID {
        if let real = UUID(uuidString: text) { return real }
        let hex = text.filter(\.isHexDigit).uppercased()
        let padded = String(repeating: "0", count: max(0, 16 - hex.count)) + hex.suffix(16)
        let a = padded.prefix(4), b = padded.dropFirst(4)
        return UUID(uuidString: "4E544653-0000-4000-\(a)-\(b)") ?? UUID()
    }
}

enum SharedState {
    private static var defaults: UserDefaults? { UserDefaults(suiteName: appGroupID) }

    static func autoReadWrite(contains key: String) -> Bool {
        (defaults?.stringArray(forKey: "autoReadWriteVolumes") ?? []).contains(key)
    }

    private static var statusFolder: URL? {
        FileManager.default.containerURL(forSecurityApplicationGroupIdentifier: appGroupID)?
            .appendingPathComponent("VolumeStatus", isDirectory: true)
    }

    /// Writes what the module decided about a volume. No file names, no paths.
    static func record(identity: VolumeIdentity, bsdName: String, assessment: cmfs_assessment,
                       mountedReadOnly: Bool, mounted: Bool, error: Int32?)
    {
        guard let folder = statusFolder else { return }
        let detail = withUnsafeBytes(of: assessment.detail) { String(decoding: $0.prefix { $0 != 0 }, as: UTF8.self) }
        let status: [String: Any] = [
            "version": 1,
            "key": identity.key,
            "bsdName": bsdName,
            "format": String(cString: cmfs_format_name(identity.format)),
            "issues": Int(assessment.issues),
            "canMount": assessment.can_mount != 0,
            "canWrite": assessment.can_write != 0,
            "mounted": mounted,
            "readOnly": mountedReadOnly,
            "error": error.map { Int($0) } ?? 0,
            "detail": detail,
            "updated": Date().timeIntervalSince1970,
        ]
        write(status, to: folder.appendingPathComponent("\(identity.key).json"))
    }

    static func recordUnmounted(identity: VolumeIdentity) {
        guard let folder = statusFolder else { return }
        let url = folder.appendingPathComponent("\(identity.key).json")
        guard let data = try? Data(contentsOf: url),
              var status = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any] else { return }
        status["mounted"] = false
        status["updated"] = Date().timeIntervalSince1970
        write(status, to: url)
    }

    private static func write(_ object: [String: Any], to url: URL) {
        do {
            try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
            let data = try JSONSerialization.data(withJSONObject: object, options: [.sortedKeys])
            try data.write(to: url, options: .atomic)
        } catch {
            moduleLog.error("Could not write the volume status: \(error.localizedDescription, privacy: .public)")
        }
    }
}

/// Runs the core's read-only check and reports through the FSKit task. Each finding is one
/// line the app parses: "crossmount: <severity> <code> <message>", then one summary line.
final class HealthCheck: @unchecked Sendable {
    private let device: BlockDevice
    private let task: FSTask
    private let progress: Progress
    private let quick: Bool
    private let cancelled = NSLock()
    private var isCancelled = false

    init(device: BlockDevice, task: FSTask, progress: Progress, quick: Bool) {
        self.device = device
        self.task = task
        self.progress = progress
        self.quick = quick
    }

    func cancel() { cancelled.withLock { isCancelled = true } }

    func run() {
        var summary = cmfs_check_summary()
        let context = Unmanaged.passRetained(self)
        let rc = cmfs_check(device.device, quick ? 1 : 0, { ctx, severity, code, message in
            let check = Unmanaged<HealthCheck>.fromOpaque(ctx!).takeUnretainedValue()
            let names = ["info", "warning", "problem"]
            let label = names[Int(max(0, min(2, severity)))]
            check.task.logMessage("crossmount: \(label) \(String(cString: code!)) \(String(cString: message!))")
        }, { ctx, permille in
            let check = Unmanaged<HealthCheck>.fromOpaque(ctx!).takeUnretainedValue()
            check.progress.completedUnitCount = Int64(permille)
            return check.cancelled.withLock { check.isCancelled } ? 1 : 0
        }, context.toOpaque(), &summary)
        context.release()
        if rc != 0 {
            task.logMessage("crossmount: problem check.failed The check could not read this volume.")
            task.didComplete(error: fsError(rc))
            return
        }
        task.logMessage("crossmount: summary directories=\(summary.directories) files=\(summary.files) symlinks=\(summary.symlinks) bytes=\(summary.bytes_in_files) problems=\(summary.problems) warnings=\(summary.warnings) complete=\(summary.complete)")
        progress.completedUnitCount = 1000
        task.didComplete(error: summary.problems > 0 ? fs_errorForPOSIXError(EIO) : nil)
    }
}
