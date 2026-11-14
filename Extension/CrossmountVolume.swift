// CrossmountVolume.swift - one mounted NTFS or ext volume: every operation Finder needs,
// mapped onto the C core.
//
// Copyright (c) 2026 Macloving. GPL-2.0-or-later, see FSModule/LICENSE.

import CMFS
import FSKit
import Foundation

/// A file, directory or link. Identity is the core's inode number, so hard links share one item.
final class CrossmountItem: FSItem, @unchecked Sendable {
    let ino: UInt64
    var parent: UInt64?

    init(ino: UInt64, parent: UInt64?) {
        self.ino = ino
        self.parent = parent
    }
}

final class CrossmountVolume: FSVolume, FSVolume.Operations, FSVolume.PathConfOperations,
    FSVolume.OpenCloseOperations, FSVolume.ReadWriteOperations, FSVolume.XattrOperations,
    FSManageableResourceMaintenanceOperations, @unchecked Sendable
{
    let device: BlockDevice
    let identity: VolumeIdentity
    let format: cmfs_format
    private let loadOptions: [String]

    private let lock = NSLock()
    private var handle: OpaquePointer?            // cmfs_volume *
    private var items: [UInt64: CrossmountItem] = [:]
    private var verifiers: [UInt64: UInt64] = [:] // directory ino -> change counter
    private var readOnly = true
    private var rootIno: UInt64 = 0

    private var isNTFS: Bool { format == CMFS_FMT_NTFS }

    init(device: BlockDevice, identity: VolumeIdentity, label: String, format: cmfs_format, loadOptions: [String]) {
        self.device = device
        self.identity = identity
        self.format = format
        self.loadOptions = loadOptions
        let name = label.isEmpty ? (format == CMFS_FMT_NTFS ? "Windows Disk" : "Linux Disk") : label
        super.init(volumeID: FSVolume.Identifier(uuid: identity.uuid), volumeName: FSFileName(string: name))
    }

    // MARK: - Mounting

    private var vol: OpaquePointer? { lock.withLock { handle } }

    /// Mounts the core with the requested access. Read-write needs both the request and a
    /// volume that is safe to write; otherwise the volume is mounted read-only and the reason
    /// goes to the shared status file the app reads.
    private func mountCore(options: [String]) -> Int32 {
        if lock.withLock({ handle != nil }) { return 0 }
        let request = MountRequest(options: loadOptions + options)
        let wantsWrite = !request.readOnly && (request.readWrite || SharedState.autoReadWrite(contains: identity.key))
        var assessment = cmfs_assessment()
        var volume: OpaquePointer?
        var mountedReadOnly = !wantsWrite
        var rc = cmfs_mount(device.device, wantsWrite ? 0 : CMFS_MOUNT_RDONLY, &volume, &assessment)
        if rc == -EROFS && wantsWrite {
            moduleLog.notice("Not safe to write (issues 0x\(String(assessment.issues, radix: 16), privacy: .public)); mounting read-only")
            mountedReadOnly = true
            rc = cmfs_mount(device.device, CMFS_MOUNT_RDONLY, &volume, &assessment)
        }
        SharedState.record(identity: identity, bsdName: device.resource.bsdName, assessment: assessment,
                           mountedReadOnly: mountedReadOnly, mounted: rc == 0, error: rc == 0 ? nil : rc)
        guard rc == 0, let volume else { return rc == 0 ? -EIO : rc }
        lock.withLock {
            handle = volume
            readOnly = mountedReadOnly
            rootIno = cmfs_root_ino(volume)
        }
        moduleLog.info("Mounted \(String(cString: cmfs_format_name(self.format)), privacy: .public) \(mountedReadOnly ? "read-only" : "read-write", privacy: .public)")
        return 0
    }

    /// Writes everything back and closes the core volume. Safe to call twice.
    func unmountCore() -> Int32 {
        let volume: OpaquePointer? = lock.withLock {
            let v = handle
            handle = nil
            items.removeAll()
            return v
        }
        guard let volume else { return 0 }
        let rc = cmfs_unmount(volume)
        SharedState.recordUnmounted(identity: identity)
        moduleLog.info("Unmounted (\(rc, privacy: .public))")
        return rc
    }

    // MARK: - Items

    private func item(for ino: UInt64, parent: UInt64?) -> CrossmountItem {
        lock.withLock {
            if let existing = items[ino] {
                if let parent { existing.parent = parent }
                return existing
            }
            let made = CrossmountItem(ino: ino, parent: parent)
            items[ino] = made
            return made
        }
    }

    private func ino(of item: FSItem) -> UInt64? {
        (item as? CrossmountItem)?.ino
    }

    private func itemID(_ ino: UInt64) -> FSItem.Identifier {
        if ino == rootIno { return .rootDirectory }
        return FSItem.Identifier(rawValue: ino) ?? .invalid
    }

    /// Once the last link to an inode is gone the core may reuse its number for a new file, so
    /// the cached item for it must not be handed out again.
    private func forgetIfGone(_ ino: UInt64, volume: OpaquePointer) {
        var attr = cmfs_attr()
        if cmfs_getattr(volume, ino, &attr) != 0 || attr.nlink == 0 {
            lock.withLock { _ = items.removeValue(forKey: ino) }
        }
    }

    private func bumpVerifier(_ dir: UInt64) {
        lock.withLock { verifiers[dir, default: 1] &+= 1 }
    }

    private func currentVerifier(for dir: UInt64) -> UInt64 {
        lock.withLock { verifiers[dir, default: 1] }
    }

    /// The name as given, then its NFC and NFD forms: macOS may send either, Linux and Windows
    /// store NFC.
    private func nameVariants(_ name: FSFileName) -> [Data] {
        var variants = [name.data]
        if let string = name.string {
            for form in [string.precomposedStringWithCanonicalMapping, string.decomposedStringWithCanonicalMapping] {
                let data = Data(form.utf8)
                if !variants.contains(data) { variants.append(data) }
            }
        }
        return variants
    }

    /// New names are stored in NFC, like Linux and Windows do.
    private func storedName(_ name: FSFileName) -> Data {
        if let string = name.string { return Data(string.precomposedStringWithCanonicalMapping.utf8) }
        return name.data
    }

    private static let typeBits: [UInt32: UInt32] = [
        UInt32(CMFS_T_FILE.rawValue): UInt32(S_IFREG), UInt32(CMFS_T_DIR.rawValue): UInt32(S_IFDIR),
        UInt32(CMFS_T_SYMLINK.rawValue): UInt32(S_IFLNK), UInt32(CMFS_T_FIFO.rawValue): UInt32(S_IFIFO),
        UInt32(CMFS_T_CHR.rawValue): UInt32(S_IFCHR), UInt32(CMFS_T_BLK.rawValue): UInt32(S_IFBLK),
        UInt32(CMFS_T_SOCK.rawValue): UInt32(S_IFSOCK),
    ]

    private func makeAttributes(_ a: cmfs_attr, parent: UInt64?) -> FSItem.Attributes {
        let attrs = FSItem.Attributes()
        attrs.type = FSItem.ItemType(rawValue: Int(a.type)) ?? .unknown
        attrs.mode = (Self.typeBits[a.type] ?? 0) | (a.mode & 0o7777)
        attrs.linkCount = a.nlink
        attrs.uid = a.uid
        attrs.gid = a.gid
        attrs.flags = bsdFlags(a.flags)
        attrs.size = a.size
        attrs.allocSize = a.alloc_size
        attrs.fileID = itemID(a.ino)
        if a.ino == rootIno {
            attrs.parentID = .parentOfRoot
        } else if let parent {
            attrs.parentID = itemID(parent)
        }
        attrs.accessTime = a.atime
        attrs.modifyTime = a.mtime
        attrs.changeTime = a.ctime
        if a.btime.tv_sec != 0 || a.btime.tv_nsec != 0 { attrs.birthTime = a.btime }
        return attrs
    }

    private func bsdFlags(_ flags: UInt32) -> UInt32 {
        var out: UInt32 = 0
        if flags & UInt32(CMFS_FLAG_HIDDEN) != 0 { out |= UInt32(UF_HIDDEN) }
        if flags & UInt32(CMFS_FLAG_IMMUTABLE) != 0 { out |= UInt32(UF_IMMUTABLE) }
        if flags & UInt32(CMFS_FLAG_APPEND) != 0 { out |= UInt32(UF_APPEND) }
        if flags & UInt32(CMFS_FLAG_NODUMP) != 0 { out |= UInt32(UF_NODUMP) }
        if flags & UInt32(CMFS_FLAG_COMPRESSED) != 0 { out |= UInt32(UF_COMPRESSED) }
        // Windows' read-only attribute is what Finder calls Locked.
        if isNTFS, flags & UInt32(CMFS_FLAG_READONLY) != 0 { out |= UInt32(UF_IMMUTABLE) }
        return out
    }

    private func cmfsFlags(fromBSD flags: UInt32) -> UInt32 {
        var out: UInt32 = 0
        if flags & UInt32(UF_HIDDEN) != 0 { out |= UInt32(CMFS_FLAG_HIDDEN) }
        if flags & UInt32(UF_IMMUTABLE) != 0 { out |= UInt32(isNTFS ? CMFS_FLAG_READONLY : CMFS_FLAG_IMMUTABLE) }
        if flags & UInt32(UF_APPEND) != 0 { out |= UInt32(CMFS_FLAG_APPEND) }
        if flags & UInt32(UF_NODUMP) != 0 { out |= UInt32(CMFS_FLAG_NODUMP) }
        return out
    }

    // MARK: - FSVolume.CommonOperations

    var supportedVolumeCapabilities: FSVolume.SupportedCapabilities {
        let caps = FSVolume.SupportedCapabilities()
        caps.supportsPersistentObjectIDs = true
        caps.supports64BitObjectIDs = true
        caps.supportsSymbolicLinks = true
        caps.supportsHardLinks = true
        caps.supportsSparseFiles = true
        caps.supports2TBFiles = true
        caps.supportsFastStatFS = true
        caps.supportsHiddenFiles = isNTFS
        caps.supportsJournal = format == CMFS_FMT_EXT3 || format == CMFS_FMT_EXT4 || isNTFS
        caps.supportsActiveJournal = false
        caps.caseFormat = isNTFS ? .insensitiveCasePreserving : .sensitive
        return caps
    }

    var volumeStatistics: FSStatFSResult {
        let result = FSStatFSResult(fileSystemTypeName: isNTFS ? "ntfs" : String(cString: cmfs_format_name(format)))
        guard let vol else { return result }
        var s = cmfs_statfs()
        guard cmfs_statfs_get(vol, &s) == 0 else { return result }
        result.blockSize = Int(s.block_size)
        result.ioSize = 1 << 20
        result.totalBlocks = s.total_blocks
        result.freeBlocks = s.free_blocks
        result.availableBlocks = s.avail_blocks
        result.usedBlocks = s.total_blocks &- s.free_blocks
        result.totalBytes = s.total_blocks &* s.block_size
        result.freeBytes = s.free_blocks &* s.block_size
        result.availableBytes = s.avail_blocks &* s.block_size
        result.usedBytes = result.totalBytes &- result.freeBytes
        result.totalFiles = s.total_files
        result.freeFiles = s.free_files
        return result
    }

    func mount(options: FSTaskOptions, replyHandler reply: @escaping ((any Error)?) -> Void) {
        let rc = mountCore(options: options.taskOptions)
        reply(rc == 0 ? nil : fsError(rc))
    }

    func unmount(replyHandler reply: @escaping () -> Void) {
        // Eject waits for every write to reach the disk.
        if let vol { _ = cmfs_sync(vol) }
        reply()
    }

    func synchronize(flags: FSSyncFlags, replyHandler reply: @escaping ((any Error)?) -> Void) {
        guard let vol else { reply(nil); return }
        let rc = cmfs_sync(vol)
        reply(rc == 0 ? nil : fsError(rc))
    }

    func reclaimItem(_ item: FSItem, replyHandler reply: @escaping ((any Error)?) -> Void) {
        if let ino = ino(of: item) {
            lock.withLock { _ = items.removeValue(forKey: ino) }
            if let vol { _ = cmfs_forget(vol, ino) }
        }
        reply(nil)
    }

    // MARK: - FSVolume.Operations

    func activate(options: FSTaskOptions, replyHandler reply: @escaping (FSItem?, (any Error)?) -> Void) {
        let rc = mountCore(options: options.taskOptions)
        guard rc == 0 else { reply(nil, fsError(rc)); return }
        reply(item(for: rootIno, parent: nil), nil)
    }

    func deactivate(options: FSDeactivateOptions, replyHandler reply: @escaping ((any Error)?) -> Void) {
        let rc = unmountCore()
        reply(rc == 0 ? nil : fsError(rc))
    }

    func lookupItem(named name: FSFileName, inDirectory directory: FSItem,
                    replyHandler reply: @escaping (FSItem?, FSFileName?, (any Error)?) -> Void)
    {
        guard let vol, let dir = ino(of: directory) else { reply(nil, nil, fs_errorForPOSIXError(EIO)); return }
        var attr = cmfs_attr()
        var rc: Int32 = -ENOENT
        for variant in nameVariants(name) {
            rc = variant.withUnsafeBytes { cmfs_lookup(vol, dir, $0.baseAddress, $0.count, &attr) }
            if rc != -ENOENT { break }
        }
        guard rc == 0 else { reply(nil, nil, fsError(rc)); return }
        reply(item(for: attr.ino, parent: dir), name, nil)
    }

    func createItem(named name: FSFileName, type: FSItem.ItemType, inDirectory directory: FSItem,
                    attributes newAttributes: FSItem.SetAttributesRequest,
                    replyHandler reply: @escaping (FSItem?, FSFileName?, (any Error)?) -> Void)
    {
        guard let vol, let dir = ino(of: directory) else { reply(nil, nil, fs_errorForPOSIXError(EIO)); return }
        let stored = storedName(name)
        let mode: UInt32 = newAttributes.isValid(.mode) ? newAttributes.mode & 0o7777 : (type == .directory ? 0o755 : 0o644)
        var attr = cmfs_attr()
        let rc: Int32 = stored.withUnsafeBytes { buf in
            switch type {
            case .file: return cmfs_create(vol, dir, buf.baseAddress, buf.count, mode, &attr)
            case .directory: return cmfs_mkdir(vol, dir, buf.baseAddress, buf.count, mode, &attr)
            default: return -ENOTSUP
            }
        }
        guard rc == 0 else { reply(nil, nil, fsError(rc)); return }
        newAttributes.consumedAttributes.insert(.mode)
        newAttributes.consumedAttributes.insert(.type)
        bumpVerifier(dir)
        // Dot files made by macOS (.DS_Store, .fseventsd) stay out of sight on Windows.
        if isNTFS, stored.first == UInt8(ascii: ".") {
            var flags = cmfs_attr()
            flags.flags = UInt32(CMFS_FLAG_HIDDEN)
            var out = cmfs_attr()
            _ = cmfs_setattr(vol, attr.ino, UInt32(CMFS_SET_FLAGS), &flags, &out)
        }
        _ = applyAttributes(newAttributes, to: attr.ino, volume: vol)
        reply(item(for: attr.ino, parent: dir), FSFileName(data: stored), nil)
    }

    func createSymbolicLink(named name: FSFileName, inDirectory directory: FSItem,
                            attributes newAttributes: FSItem.SetAttributesRequest, linkContents contents: FSFileName,
                            replyHandler reply: @escaping (FSItem?, FSFileName?, (any Error)?) -> Void)
    {
        guard let vol, let dir = ino(of: directory) else { reply(nil, nil, fs_errorForPOSIXError(EIO)); return }
        let stored = storedName(name)
        let target = contents.data
        var attr = cmfs_attr()
        let rc: Int32 = stored.withUnsafeBytes { n in
            target.withUnsafeBytes { t in
                cmfs_symlink(vol, dir, n.baseAddress, n.count, t.baseAddress?.assumingMemoryBound(to: CChar.self), t.count, &attr)
            }
        }
        guard rc == 0 else { reply(nil, nil, fsError(rc)); return }
        bumpVerifier(dir)
        reply(item(for: attr.ino, parent: dir), FSFileName(data: stored), nil)
    }

    func createLink(to item: FSItem, named name: FSFileName, inDirectory directory: FSItem,
                    replyHandler reply: @escaping (FSFileName?, (any Error)?) -> Void)
    {
        guard let vol, let dir = ino(of: directory), let target = ino(of: item) else {
            reply(nil, fs_errorForPOSIXError(EIO)); return
        }
        let stored = storedName(name)
        var attr = cmfs_attr()
        let rc = stored.withUnsafeBytes { cmfs_link(vol, target, dir, $0.baseAddress, $0.count, &attr) }
        guard rc == 0 else { reply(nil, fsError(rc)); return }
        bumpVerifier(dir)
        reply(FSFileName(data: stored), nil)
    }

    func renameItem(_ item: FSItem, inDirectory sourceDirectory: FSItem, named sourceName: FSFileName,
                    to destinationName: FSFileName, inDirectory destinationDirectory: FSItem, overItem: FSItem?,
                    replyHandler reply: @escaping (FSFileName?, (any Error)?) -> Void)
    {
        guard let vol, let src = ino(of: sourceDirectory), let dst = ino(of: destinationDirectory) else {
            reply(nil, fs_errorForPOSIXError(EIO)); return
        }
        let to = storedName(destinationName)
        var rc: Int32 = -ENOENT
        for from in nameVariants(sourceName) {
            rc = from.withUnsafeBytes { f in
                to.withUnsafeBytes { t in cmfs_rename(vol, src, f.baseAddress, f.count, dst, t.baseAddress, t.count) }
            }
            if rc != -ENOENT { break }
        }
        guard rc == 0 else { reply(nil, fsError(rc)); return }
        if let moved = item as? CrossmountItem { moved.parent = dst }
        if let replaced = overItem.flatMap({ ino(of: $0) }) { forgetIfGone(replaced, volume: vol) }
        bumpVerifier(src)
        bumpVerifier(dst)
        reply(FSFileName(data: to), nil)
    }

    func removeItem(_ item: FSItem, named name: FSFileName, fromDirectory directory: FSItem,
                    replyHandler reply: @escaping ((any Error)?) -> Void)
    {
        guard let vol, let dir = ino(of: directory), let target = ino(of: item) else {
            reply(fs_errorForPOSIXError(EIO)); return
        }
        var attr = cmfs_attr()
        let isDirectory = cmfs_getattr(vol, target, &attr) == 0 && attr.type == UInt32(CMFS_T_DIR.rawValue)
        var rc: Int32 = -ENOENT
        for variant in nameVariants(name) {
            rc = variant.withUnsafeBytes { buf in
                isDirectory ? cmfs_rmdir(vol, dir, buf.baseAddress, buf.count)
                    : cmfs_unlink(vol, dir, buf.baseAddress, buf.count)
            }
            if rc != -ENOENT { break }
        }
        if rc == 0 {
            bumpVerifier(dir)
            forgetIfGone(target, volume: vol)
        }
        reply(rc == 0 ? nil : fsError(rc))
    }

    func getAttributes(_ desiredAttributes: FSItem.GetAttributesRequest, of item: FSItem,
                       replyHandler reply: @escaping (FSItem.Attributes?, (any Error)?) -> Void)
    {
        guard let vol, let target = item as? CrossmountItem else { reply(nil, fs_errorForPOSIXError(EIO)); return }
        var attr = cmfs_attr()
        let rc = cmfs_getattr(vol, target.ino, &attr)
        guard rc == 0 else { reply(nil, fsError(rc)); return }
        reply(makeAttributes(attr, parent: target.parent), nil)
    }

    /// Applies what a set-attributes request asks for and marks it consumed.
    private func applyAttributes(_ request: FSItem.SetAttributesRequest, to ino: UInt64, volume: OpaquePointer) -> Int32 {
        var input = cmfs_attr()
        var mask: UInt32 = 0
        if request.isValid(.size) {
            let rc = cmfs_truncate(volume, ino, request.size)
            if rc != 0 { return rc }
            request.consumedAttributes.insert(.size)
        }
        if request.isValid(.mode) && !request.wasAttributeConsumed(.mode) {
            input.mode = request.mode & 0o7777
            mask |= UInt32(CMFS_SET_MODE)
            request.consumedAttributes.insert(.mode)
        }
        if request.isValid(.uid) {
            input.uid = request.uid
            if !isNTFS { mask |= UInt32(CMFS_SET_UID) }
            request.consumedAttributes.insert(.uid)
        }
        if request.isValid(.gid) {
            input.gid = request.gid
            if !isNTFS { mask |= UInt32(CMFS_SET_GID) }
            request.consumedAttributes.insert(.gid)
        }
        if request.isValid(.accessTime) {
            input.atime = request.accessTime
            mask |= UInt32(CMFS_SET_ATIME)
            request.consumedAttributes.insert(.accessTime)
        }
        if request.isValid(.modifyTime) {
            input.mtime = request.modifyTime
            mask |= UInt32(CMFS_SET_MTIME)
            request.consumedAttributes.insert(.modifyTime)
        }
        if request.isValid(.changeTime) {
            input.ctime = request.changeTime
            mask |= UInt32(CMFS_SET_CTIME)
            request.consumedAttributes.insert(.changeTime)
        }
        if request.isValid(.birthTime) {
            input.btime = request.birthTime
            mask |= UInt32(CMFS_SET_BTIME)
            request.consumedAttributes.insert(.birthTime)
        }
        if request.isValid(.flags) {
            input.flags = cmfsFlags(fromBSD: request.flags)
            mask |= UInt32(CMFS_SET_FLAGS)
            request.consumedAttributes.insert(.flags)
        }
        guard mask != 0 else { return 0 }
        var output = cmfs_attr()
        return cmfs_setattr(volume, ino, mask, &input, &output)
    }

    func setAttributes(_ newAttributes: FSItem.SetAttributesRequest, on item: FSItem,
                       replyHandler reply: @escaping (FSItem.Attributes?, (any Error)?) -> Void)
    {
        guard let vol, let target = item as? CrossmountItem else { reply(nil, fs_errorForPOSIXError(EIO)); return }
        let rc = applyAttributes(newAttributes, to: target.ino, volume: vol)
        guard rc == 0 else { reply(nil, fsError(rc)); return }
        var attr = cmfs_attr()
        let grc = cmfs_getattr(vol, target.ino, &attr)
        guard grc == 0 else { reply(nil, fsError(grc)); return }
        reply(makeAttributes(attr, parent: target.parent), nil)
    }

    func enumerateDirectory(_ directory: FSItem, startingAt cookie: FSDirectoryCookie, verifier: FSDirectoryVerifier,
                            attributes: FSItem.GetAttributesRequest?, packer: FSDirectoryEntryPacker,
                            replyHandler reply: @escaping (FSDirectoryVerifier, (any Error)?) -> Void)
    {
        guard let vol, let dir = directory as? CrossmountItem else { reply(FSDirectoryVerifier(0), fs_errorForPOSIXError(EIO)); return }
        let current = FSDirectoryVerifier(rawValue: currentVerifier(for: dir.ino))
        if cookie.rawValue != 0 && verifier.rawValue != 0 && verifier != current {
            reply(current, NSError(domain: FSKitErrorDomain, code: FSError.Code.invalidDirectoryCookie.rawValue))
            return
        }
        // Cookies: 0 starts with ".", 1 is after ".", 2 is after ".." (the core's cookie 0),
        // and every later cookie is the core's cookie plus 2.
        var position = cookie.rawValue
        if position == 0 {
            let attrs = attributes.flatMap { _ in self.attributesFor(ino: dir.ino, parent: dir.parent, volume: vol) }
            guard packer.packEntry(name: FSFileName(string: "."), itemType: .directory, itemID: itemID(dir.ino),
                                   nextCookie: FSDirectoryCookie(rawValue: 1), attributes: attrs) else {
                reply(current, nil); return
            }
            position = 1
        }
        if position == 1 {
            let parentIno = dir.ino == rootIno ? rootIno : (dir.parent ?? rootIno)
            let attrs = attributes.flatMap { _ in self.attributesFor(ino: parentIno, parent: nil, volume: vol) }
            guard packer.packEntry(name: FSFileName(string: ".."), itemType: .directory,
                                   itemID: dir.ino == rootIno ? .parentOfRoot : itemID(parentIno),
                                   nextCookie: FSDirectoryCookie(rawValue: 2), attributes: attrs) else {
                reply(current, nil); return
            }
            position = 2
        }
        let context = EnumerationContext(volume: self, handle: vol, directory: dir.ino, packer: packer,
                                         wantsAttributes: attributes != nil)
        let rc = withExtendedLifetime(context) {
            cmfs_readdir(vol, dir.ino, position - 2, { ctx, name, length, ino, type, _, next in
                let context = Unmanaged<EnumerationContext>.fromOpaque(ctx!).takeUnretainedValue()
                let data = Data(bytes: name!, count: length)
                return context.pack(name: data, ino: ino, type: type, nextCookie: next + 2) ? 0 : 1
            }, Unmanaged.passUnretained(context).toOpaque())
        }
        reply(current, rc == 0 ? nil : fsError(rc))
    }

    fileprivate func attributesFor(ino: UInt64, parent: UInt64?, volume: OpaquePointer) -> FSItem.Attributes? {
        var attr = cmfs_attr()
        guard cmfs_getattr(volume, ino, &attr) == 0 else { return nil }
        return makeAttributes(attr, parent: parent)
    }

    fileprivate func packItemID(_ ino: UInt64) -> FSItem.Identifier { itemID(ino) }

    func readSymbolicLink(_ item: FSItem, replyHandler reply: @escaping (FSFileName?, (any Error)?) -> Void) {
        guard let vol, let target = ino(of: item) else { reply(nil, fs_errorForPOSIXError(EIO)); return }
        var buffer = [CChar](repeating: 0, count: 4096)
        var length = 0
        let rc = cmfs_readlink(vol, target, &buffer, buffer.count, &length)
        guard rc == 0 else { reply(nil, fsError(rc)); return }
        let data = buffer.withUnsafeBufferPointer { Data(buffer: UnsafeBufferPointer(start: $0.baseAddress, count: length)) }
        reply(FSFileName(data: data), nil)
    }

    // MARK: - FSVolume.PathConfOperations

    var maximumLinkCount: Int { isNTFS ? 1024 : 65000 }
    var maximumNameLength: Int { 255 }
    var restrictsOwnershipChanges: Bool { false }
    var truncatesLongNames: Bool { false }
    var maximumXattrSize: Int { isNTFS ? Int(Int32.max) : 4096 }
    var maximumFileSize: UInt64 { isNTFS ? (1 << 44) : (1 << 44) }

    // MARK: - Open and close

    func openItem(_ item: FSItem, modes: FSVolume.OpenModes, replyHandler reply: @escaping ((any Error)?) -> Void) {
        if modes.contains(.write), lock.withLock({ readOnly }) {
            reply(fs_errorForPOSIXError(EROFS)); return
        }
        reply(nil)
    }

    func closeItem(_ item: FSItem, modes: FSVolume.OpenModes, replyHandler reply: @escaping ((any Error)?) -> Void) {
        if modes.isEmpty, let vol, let target = ino(of: item) { _ = cmfs_close(vol, target) }
        reply(nil)
    }

    // MARK: - Read and write

    func read(from item: FSItem, at offset: off_t, length: Int, into buffer: FSMutableFileDataBuffer,
              replyHandler reply: @escaping (Int, (any Error)?) -> Void)
    {
        guard let vol, let target = ino(of: item) else { reply(0, fs_errorForPOSIXError(EIO)); return }
        var done = 0
        let rc = buffer.withUnsafeMutableBytes { raw -> Int32 in
            cmfs_read(vol, target, UInt64(offset), raw.baseAddress, min(length, raw.count), &done)
        }
        reply(done, rc == 0 ? nil : fsError(rc))
    }

    func write(contents: Data, to item: FSItem, at offset: off_t, replyHandler reply: @escaping (Int, (any Error)?) -> Void) {
        guard let vol, let target = ino(of: item) else { reply(0, fs_errorForPOSIXError(EIO)); return }
        var done = 0
        let rc = contents.withUnsafeBytes { cmfs_write(vol, target, UInt64(offset), $0.baseAddress, $0.count, &done) }
        reply(done, rc == 0 ? nil : fsError(rc))
    }

    // MARK: - Extended attributes

    func getXattr(named name: FSFileName, of item: FSItem, replyHandler reply: @escaping (Data?, (any Error)?) -> Void) {
        guard let vol, let target = ino(of: item), let key = name.string else { reply(nil, fs_errorForPOSIXError(ENOATTR)); return }
        var size = 0
        var rc = cmfs_getxattr(vol, target, key, nil, 0, &size)
        guard rc == 0 else { reply(nil, fsError(rc)); return }
        var data = Data(count: size)
        var got = 0
        rc = data.withUnsafeMutableBytes { cmfs_getxattr(vol, target, key, $0.baseAddress, size, &got) }
        guard rc == 0 else { reply(nil, fsError(rc)); return }
        reply(data.prefix(got), nil)
    }

    func setXattr(named name: FSFileName, to value: Data?, on item: FSItem, policy: FSVolume.SetXattrPolicy,
                  replyHandler reply: @escaping ((any Error)?) -> Void)
    {
        guard let vol, let target = ino(of: item), let key = name.string else { reply(fs_errorForPOSIXError(EINVAL)); return }
        let rc: Int32
        if policy == .delete || value == nil {
            rc = cmfs_removexattr(vol, target, key)
        } else {
            let flags: Int32 = switch policy {
            case .mustCreate: CMFS_XATTR_CREATE
            case .mustReplace: CMFS_XATTR_REPLACE
            default: 0
            }
            rc = value!.withUnsafeBytes { cmfs_setxattr(vol, target, key, $0.baseAddress, $0.count, flags) }
        }
        reply(rc == 0 ? nil : fsError(rc))
    }

    func listXattrs(of item: FSItem, replyHandler reply: @escaping ([FSFileName]?, (any Error)?) -> Void) {
        guard let vol, let target = ino(of: item) else { reply(nil, fs_errorForPOSIXError(EIO)); return }
        var size = 0
        var rc = cmfs_listxattr(vol, target, nil, 0, &size)
        guard rc == 0 else { reply(nil, fsError(rc)); return }
        if size == 0 { reply([], nil); return }
        var buffer = [CChar](repeating: 0, count: size)
        var got = 0
        rc = cmfs_listxattr(vol, target, &buffer, size, &got)
        guard rc == 0 else { reply(nil, fsError(rc)); return }
        let names = buffer.prefix(got).split(separator: 0).map { slice in
            FSFileName(data: Data(slice.map { UInt8(bitPattern: $0) }))
        }
        reply(names, nil)
    }

    // MARK: - Check (fsck_fskit)

    func startCheck(task: FSTask, options: FSTaskOptions) throws -> Progress {
        let quick = options.taskOptions.contains("-q")
        let progress = Progress(totalUnitCount: 1000)
        let checker = HealthCheck(device: device, task: task, progress: progress, quick: quick)
        task.cancellationHandler = {
            checker.cancel()
            return nil
        }
        Thread.detachNewThread { checker.run() }
        return progress
    }

    func startFormat(task: FSTask, options: FSTaskOptions) throws -> Progress {
        throw fs_errorForPOSIXError(ENOTSUP)
    }
}

/// Carries one directory listing through the C callback.
private final class EnumerationContext {
    let volume: CrossmountVolume
    let handle: OpaquePointer
    let directory: UInt64
    let packer: FSDirectoryEntryPacker
    let wantsAttributes: Bool

    init(volume: CrossmountVolume, handle: OpaquePointer, directory: UInt64, packer: FSDirectoryEntryPacker, wantsAttributes: Bool) {
        self.volume = volume
        self.handle = handle
        self.directory = directory
        self.packer = packer
        self.wantsAttributes = wantsAttributes
    }

    /// Returns false when the packer is full; the listing resumes at this entry's cookie.
    func pack(name: Data, ino: UInt64, type: UInt32, nextCookie: UInt64) -> Bool {
        let attrs = wantsAttributes ? volume.attributesFor(ino: ino, parent: directory, volume: handle) : nil
        return packer.packEntry(name: FSFileName(data: name), itemType: FSItem.ItemType(rawValue: Int(type)) ?? .unknown,
                                itemID: volume.packItemID(ino), nextCookie: FSDirectoryCookie(rawValue: nextCookie),
                                attributes: attrs)
    }
}
