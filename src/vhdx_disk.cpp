// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)
//
// Hyper-V virtual disk (VHD/VHDX) source/target
//
// A virtual disk is reached through the Windows virtual disk service, the same
// one Hyper-V itself uses: it is opened and queried through virtdisk.dll, then
// attached -- surfaced as a disk device of the host -- and read or written
// through that device. 
// Attaching is what turns a VHDX, a differencing chain of AVHDXs, or a VHD into
// the plain run of sectors the guest sees, so the library never has to
// understand any of those formats itself.
//
#include "vhdx_disk.h"

#include <windows.h>

#include <sddl.h>
#include <winnetwk.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <cwchar>
#include <iterator>

#include "disk_detail.h"
#include "virtdisk_api.h"
#include "win_disk.h"
#include "win_util.h"

namespace {

using Disk::ErrorCode;

// virtdisk.h declares these through DEFINE_GUID, which only defines them in a
// translation unit that includes initguid.h first -- and then in every one
// that does. Values of their own sidestep both the link error and the clash.
constexpr GUID kVendorUnknown = {0x00000000, 0x0000, 0x0000, {0, 0, 0, 0, 0, 0, 0, 0}};
constexpr GUID kVendorMicrosoft = {0xEC984AEC, 0xA0F9, 0x47E9, {0x90, 0x1F, 0x71, 0x41, 0x5A, 0x66, 0x34, 0x5B}};

// What GET_VIRTUAL_DISK_INFO_PROVIDER_SUBTYPE answers with.
constexpr ULONG kSubtypeFixed = 2;
constexpr ULONG kSubtypeDynamic = 3;
constexpr ULONG kSubtypeDifferencing = 4;

// Who may open the disk device a virtual disk is attached as: the system and administrators.
// Left to itself the attach would take the image file's ACL, which on a Hyper-V host grants
// the VM's own account and whatever the folder passes down -- and anyone the device is open
// to can read the guest's disk.
constexpr const wchar_t* kAttachedDiskSddl = L"O:BAG:BAD:(A;;GA;;;SY)(A;;GA;;;BA)";

// The attach returns once the virtual disk service has the disk, and the disk
// device may appear a moment later: Plug and Play has to build it first.
constexpr DWORD kSurfaceTimeoutMs = 15000;
constexpr DWORD kSurfacePollMs = 100;

// Attaches a disk as a bare device that Plug and Play never sees, so that Windows finds no volumes on it to mount.
// It is ATTACH_VIRTUAL_DISK_FLAG_NON_PNP in the virtdisk.h of newer SDKs, which MinGW-w64's does not have.
constexpr auto kAttachNonPnp = static_cast<ATTACH_VIRTUAL_DISK_FLAG>(0x00000040);

// The block sizes a dynamic disk can have: a VHDX takes any power of two in its range, a VHD one of two sizes.
constexpr uint32_t kVhdxMinBlockSize = 1u << 20;
constexpr uint32_t kVhdxMaxBlockSize = 256u << 20;
constexpr uint32_t kVhdBlockSizes[] = {512u << 10, 2u << 20};

// How often the creation of a fixed disk is asked how far it is, and how often it says so.
constexpr DWORD kCreatePollMs = 500;
constexpr DWORD kCreateReportMs = 10000;

// How many changed ranges one QueryChangesVirtualDisk call may hand back. The
// call stops early when they run out and says how far it got, so this only
// sets how many calls a heavily changed disk takes.
constexpr ULONG kRangesPerQuery = 4096;

const char* const kInUseForBackup =
    "The disk is in use, most likely by a running virtual machine. Back up a checkpoint\n"
    "of the VM instead: once it has one, the disk the checkpoint refers to is no longer\n"
    "written to and can be read while the VM runs.";

const char* const kInUseForRestore =
    "The disk is in use -- is its virtual machine running? A disk can only be restored\n"
    "to while nothing else has it open.";

const char* const kCannotKeepUnmounted =
    "This version of Windows may be too old to attach a disk without mounting the file\n"
    "systems on it, which would change them. Restore the whole chain to a new disk instead.";

const char* const kChangeIdLost =
    "A change id is only good for the disk that issued it, and only as\n"
    "long as its tracking lasts: a disk that was moved, merged or\n"
    "replaced starts over. Take a full backup to start a new chain.";

const char* const kOtherAccount =
    "This host is already connected to that server under another account;\n"
    "disconnect it first ('net use'), or leave the credentials out to use\n"
    "the connection that is there.";

// The virtual disk entry points, bound by VirtDisk::loadLibrary. Nothing in
// this file may call through them before openReader or openWriter has done so.
const VirtDisk::Api& virtdisk()
{
    return VirtDisk::api();
}

std::string lowerExtension(const std::string& path)
{
    const size_t slash = path.find_last_of("\\/");
    const size_t dot = path.find_last_of('.');

    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) {
        return {};
    }

    std::string extension = path.substr(dot);
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return extension;
}

// Reads `length` bytes at `offset` of a file; false when it could not.
bool readHead(HANDLE file, uint64_t offset, char* pBuf, uint32_t length)
{
    return Win::readAt(file, offset, pBuf, length) == ERROR_SUCCESS;
}

// The format of an image, told by its name the way Hyper-V tells it, and
// failing that by what the file holds: a VHDX starts with "vhdxfile", a VHD
// ends -- and, when it is dynamic, also starts -- with a "conectix" footer.
// Left undecided, the virtual disk service goes by the name alone and turns
// down one it does not know.
ULONG deviceTypeOf(const std::string& path)
{
    const std::string extension = lowerExtension(path);

    if (extension == ".vhdx" || extension == ".avhdx") {
        return VIRTUAL_STORAGE_TYPE_DEVICE_VHDX;
    }
    if (extension == ".vhd" || extension == ".avhd") {
        return VIRTUAL_STORAGE_TYPE_DEVICE_VHD;
    }

    Win::Handle file(CreateFileW(Win::widen(path).c_str(), GENERIC_READ,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, 0, nullptr));
    LARGE_INTEGER size = {};
    char signature[8] = {};

    if (!file.valid() || !GetFileSizeEx(file.get(), &size) || size.QuadPart < 512) {
        return VIRTUAL_STORAGE_TYPE_DEVICE_UNKNOWN;
    }

    if (readHead(file.get(), 0, signature, sizeof(signature))) {
        if (std::memcmp(signature, "vhdxfile", sizeof(signature)) == 0) {
            return VIRTUAL_STORAGE_TYPE_DEVICE_VHDX;
        }
        if (std::memcmp(signature, "conectix", sizeof(signature)) == 0) {
            return VIRTUAL_STORAGE_TYPE_DEVICE_VHD;
        }
    }

    if (readHead(file.get(), static_cast<uint64_t>(size.QuadPart) - 512, signature,
                 sizeof(signature))
        && std::memcmp(signature, "conectix", sizeof(signature)) == 0) {
        return VIRTUAL_STORAGE_TYPE_DEVICE_VHD;
    }
    return VIRTUAL_STORAGE_TYPE_DEVICE_UNKNOWN;
}

const char* formatName(ULONG deviceId)
{
    switch (deviceId) {
        case VIRTUAL_STORAGE_TYPE_DEVICE_VHD:  return "VHD";
        case VIRTUAL_STORAGE_TYPE_DEVICE_VHDX: return "VHDX";
        case VIRTUAL_STORAGE_TYPE_DEVICE_ISO:  return "ISO";
        default:                               return "unknown";
    }
}

const char* subtypeName(ULONG subtype)
{
    switch (subtype) {
        case kSubtypeFixed:        return "fixed";
        case kSubtypeDynamic:      return "dynamic";
        case kSubtypeDifferencing: return "differencing";
        default:                   return "unknown";
    }
}

bool validBlockSize(ULONG deviceId, uint32_t blockSize)
{
    if (deviceId == VIRTUAL_STORAGE_TYPE_DEVICE_VHD) {
        return std::find(std::begin(kVhdBlockSizes), std::end(kVhdBlockSizes), blockSize) != std::end(kVhdBlockSizes);
    }
    return blockSize >= kVhdxMinBlockSize && blockSize <= kVhdxMaxBlockSize && (blockSize & (blockSize - 1)) == 0;
}

// Waits for a disk that is being created and reports how far the creation is.
// A fixed disk is filled with zeros as it is created, which takes minutes for a large one.
// A stop asks Windows to give the creation up, and is over when Windows has done so: until then `pending` is in use.
DWORD waitForCreation(HANDLE disk, OVERLAPPED& pending, const std::string& path, const std::stop_token& stop)
{
    DWORD sinceReport = 0;
    bool stopping = false;

    for (;;) {
        VIRTUAL_DISK_PROGRESS progress = {};
        const DWORD error = virtdisk().getVirtualDiskOperationProgress(disk, &pending, &progress);

        if (error != ERROR_SUCCESS) {
            return error;
        }
        if (progress.OperationStatus != ERROR_IO_PENDING) {
            return progress.OperationStatus;
        }

        if (stop.stop_requested() && !stopping) {
            stopping = true;
            CancelIoEx(disk, &pending);
        }

        if (sinceReport >= kCreateReportMs && progress.CompletionValue > 0) {
            Disk::Detail::info("Allocating '" + path + "': "
                               + std::to_string(progress.CurrentValue * 100 / progress.CompletionValue) + "% done");
            sinceReport = 0;
        }

        WaitForSingleObject(pending.hEvent, kCreatePollMs);
        sinceReport += kCreatePollMs;
    }
}

// Both reading and writing a virtual disk go through attaching it, and the
// attach is closed to anyone without a full administrator token. Checked up
// front, so that a backup that cannot work says why before it opens anything.
Disk::Error checkElevated(const std::string& path)
{
    if (Win::isElevated()) {
        return {};
    }
    return Disk::Error(ErrorCode::IoError,
                       "'" + path + "' has to be attached to be read or written, "
                       "which needs an elevated (administrator) process",
                       ERROR_ELEVATION_REQUIRED);
}

class VirtualDisk : public IDiskReader, public IDiskWriter
{
public:
    ~VirtualDisk() override { release(); }

    void setStopToken(std::stop_token token) override { m_stop = std::move(token); }

    Disk::Error open(const std::string& path, bool readOnly)
    {
        m_path = path;
        m_readOnly = readOnly;

        const ULONG deviceId = deviceTypeOf(path);
        VIRTUAL_STORAGE_TYPE storageType = {
            deviceId,
            deviceId == VIRTUAL_STORAGE_TYPE_DEVICE_UNKNOWN ? kVendorUnknown : kVendorMicrosoft
        };

        // Version 2 opens take their access from ReadOnly rather than from an
        // access mask, which has to be left at NONE, and the resulting handle
        // may be attached, queried and asked for changes alike.
        OPEN_VIRTUAL_DISK_PARAMETERS parameters = {};
        parameters.Version = OPEN_VIRTUAL_DISK_VERSION_2;
        parameters.Version2.GetInfoOnly = FALSE;
        parameters.Version2.ReadOnly = readOnly ? TRUE : FALSE;

        const DWORD code = virtdisk().openVirtualDisk(&storageType, Win::widen(path).c_str(),
                                                      VIRTUAL_DISK_ACCESS_NONE,
                                                      OPEN_VIRTUAL_DISK_FLAG_NONE, &parameters,
                                                      m_handle.put());
        if (code != ERROR_SUCCESS) {
            // Whatever the call left behind is not a handle to close.
            m_handle.release();

            return Win::failed("failed to open virtual disk '" + path + "'", code)
                .withHint(code == ERROR_SHARING_VIOLATION ? inUseHint() : "");
        }

        return readGeometry();
    }

    Disk::Error create(const std::string& path, const DiskGeometry& image, const Vhdx::CreateOptions& layout)
    {
        const std::string extension = lowerExtension(path);
        ULONG deviceId = VIRTUAL_STORAGE_TYPE_DEVICE_UNKNOWN;

        if (extension == ".vhdx") {
            deviceId = VIRTUAL_STORAGE_TYPE_DEVICE_VHDX;
        } else if (extension == ".vhd") {
            deviceId = VIRTUAL_STORAGE_TYPE_DEVICE_VHD;
        } else {
            // Hyper-V will not attach an image to a VM under any other name, so
            // guessing would only defer the failure to a worse moment.
            return Disk::Error(ErrorCode::InvalidArgument,
                               "cannot tell from its name whether to create '" + path
                                   + "' as a VHDX or a VHD; name it .vhdx (or .vhd)");
        }

        // A VHD knows only 512-byte sectors; a VHDX knows 512 and 4096.
        if ((image.sectorSize != 512 && image.sectorSize != 4096)
            || (deviceId == VIRTUAL_STORAGE_TYPE_DEVICE_VHD && image.sectorSize != 512)) {
            return Disk::Error(ErrorCode::NotSupported,
                               "a " + std::string(formatName(deviceId)) + " cannot hold the backup's "
                                   + std::to_string(image.sectorSize) + "-byte sectors"
                                   + (deviceId == VIRTUAL_STORAGE_TYPE_DEVICE_VHD
                                          ? "; restore it to a .vhdx instead"
                                          : ""));
        }

        // A fixed disk has no blocks to size, so the block size is for a dynamic disk only.
        const uint32_t blockSize = layout.fixed ? 0 : layout.blockSize;

        if (blockSize != 0 && !validBlockSize(deviceId, blockSize)) {
            return Disk::Error(ErrorCode::InvalidArgument,
                               "a " + std::string(formatName(deviceId)) + " cannot have blocks of "
                                   + std::to_string(blockSize) + " bytes; "
                                   + (deviceId == VIRTUAL_STORAGE_TYPE_DEVICE_VHD
                                          ? "a VHD takes 524288 or 2097152"
                                          : "a VHDX takes a power of two from 1048576 to 268435456"));
        }

        const uint64_t size = image.sectors * image.sectorSize;

        CREATE_VIRTUAL_DISK_PARAMETERS parameters = {};
        parameters.Version = CREATE_VIRTUAL_DISK_VERSION_2;
        parameters.Version2.MaximumSize = size;
        parameters.Version2.BlockSizeInBytes = blockSize; // zero is the format's default
        parameters.Version2.SectorSizeInBytes = image.sectorSize;

        // Only a VHDX records a physical sector size of its own; anything the
        // backup reports other than the two it knows is left to its default.
        if (deviceId == VIRTUAL_STORAGE_TYPE_DEVICE_VHDX
            && (image.phySectorSize == 512 || image.phySectorSize == 4096)) {
            parameters.Version2.PhysicalSectorSizeInBytes = image.phySectorSize;
        }

        VIRTUAL_STORAGE_TYPE storageType = {deviceId, kVendorMicrosoft};
        Win::Handle created;
        DWORD code = ERROR_SUCCESS;

        if (layout.fixed) {
            // A fixed disk gets all its room now. The call is started and then followed,
            // so that a long creation shows that it is going on.
            Win::Handle done(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            OVERLAPPED pending = {};
            pending.hEvent = done.get();

            code = virtdisk().createVirtualDisk(
                &storageType, Win::widen(path).c_str(), VIRTUAL_DISK_ACCESS_NONE, nullptr,
                CREATE_VIRTUAL_DISK_FLAG_FULL_PHYSICAL_ALLOCATION, 0, &parameters, &pending, created.put());
            if (code == ERROR_IO_PENDING) {
                code = waitForCreation(created.get(), pending, path, m_stop);
            }
        } else {
            // No flags means dynamic: the file grows as the restore writes to it,
            // like the sparse file a plain restore target is.
            code = virtdisk().createVirtualDisk(
                &storageType, Win::widen(path).c_str(), VIRTUAL_DISK_ACCESS_NONE, nullptr,
                CREATE_VIRTUAL_DISK_FLAG_NONE, 0, &parameters, nullptr, created.put());
        }
        if (code != ERROR_SUCCESS) {
            if (layout.fixed && created.valid()) {
                // Nothing was at the path before, so what a failed creation left there is this run's to remove.
                created.close();
                DeleteFileW(Win::widen(path).c_str());
            } else {
                created.release();
            }
            if (m_stop.stop_requested()) {
                return Disk::Detail::cancelled();
            }
            return Win::failed("failed to create virtual disk '" + path + "' of " + std::to_string(size) + " bytes",
                               code);
        }

        // From here on the file is this run's to remove if the restore does
        // not finish.
        m_path = path;
        m_created = true;
        m_blank = Disk::Detail::BlankTail(true);
        created.close();

        Disk::Detail::info("Created " + std::string(layout.fixed ? "fixed " : "dynamic ") + formatName(deviceId) + " '"
                           + path + "' of " + std::to_string(size) + " bytes"
                           + (blockSize != 0 ? " with blocks of " + std::to_string(blockSize) + " bytes" : ""));

        // Reopened rather than attached through the handle the create returned,
        // which is the path every other disk takes.
        return open(path, false);
    }

    void readProperties(Vhdx::DiskProperties& properties)
    {
        GET_VIRTUAL_DISK_INFO info = {};
        ULONG size = sizeof(info);

        info.Version = GET_VIRTUAL_DISK_INFO_VIRTUAL_STORAGE_TYPE;
        if (virtdisk().getVirtualDiskInformation(m_handle.get(), &size, &info, nullptr) == ERROR_SUCCESS) {
            properties.format = formatName(info.VirtualStorageType.DeviceId);
        }

        info = {};
        size = sizeof(info);
        info.Version = GET_VIRTUAL_DISK_INFO_PROVIDER_SUBTYPE;
        if (virtdisk().getVirtualDiskInformation(m_handle.get(), &size, &info, nullptr) == ERROR_SUCCESS) {
            properties.type = subtypeName(info.ProviderSubtype);
        }

        properties.changeTrackingId = readChangeTrackingId();
        m_changeTracking = !properties.changeTrackingId.empty();
    }

    // Works out what changed since changeId, when the disk is opened rather
    // than when the copy asks for its ranges: a change id the disk does not
    // know then fails the backup before anything is attached or written.
    Disk::Error collectChanges(const std::string& changeId)
    {
        if (!virtdisk().queryChangesVirtualDisk) {
            return Disk::Error(ErrorCode::NotSupported,
                               "this version of Windows has no resilient change tracking, "
                               "which incremental backups need (Windows 10 1607 or Windows Server "
                               "2016 and later)");
        }

        if (!m_changeTracking) {
            return Disk::Error(ErrorCode::IoError,
                               "resilient change tracking is not enabled on '" + m_path
                                   + "', so nothing can tell what changed since '" + changeId
                                   + "'; take a full backup instead");
        }

        const std::wstring id = Win::widen(changeId);
        std::vector<QUERY_CHANGES_VIRTUAL_DISK_RANGE> batch(kRangesPerQuery);
        uint64_t offset = 0;

        while (offset < m_virtualSize) {
            if (m_stop.stop_requested()) {
                return Disk::Detail::cancelled();
            }
            ULONG count = kRangesPerQuery;
            ULONG64 processed = 0;

            const DWORD code = virtdisk().queryChangesVirtualDisk(
                m_handle.get(), id.c_str(), offset, m_virtualSize - offset,
                QUERY_CHANGES_VIRTUAL_DISK_FLAG_NONE, batch.data(), &count, &processed);
            if (code != ERROR_SUCCESS) {
                return Win::failed("failed to query what changed on '" + m_path + "' since change id '"
                                       + changeId + "'",
                                   code)
                    .withHint(kChangeIdLost);
            }

            for (ULONG i = 0; i < count; ++i) {
                addChange(batch[i].ByteOffset, batch[i].ByteLength);
            }

            // A reply that does not move past the offset asked about would spin
            // here forever. Taking it for the end of the disk would quietly
            // leave the rest out of the incremental, so it is a failure.
            if (processed == 0) {
                return Disk::Error(ErrorCode::IoError,
                                   "change tracking of '" + m_path + "' stopped reporting at offset "
                                       + std::to_string(offset) + " of " + std::to_string(m_virtualSize));
            }
            offset += processed;
        }

        mergeChanges();
        m_incremental = true;
        return {};
    }

    Disk::Error attach()
    {
        // Administrators hold the privilege attaching needs, but it starts out
        // disabled. Should it be missing, the attach itself says so.
        Win::enablePrivilege(L"SeManageVolumePrivilege");

        PSECURITY_DESCRIPTOR pSecurity = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                kAttachedDiskSddl, SDDL_REVISION_1, &pSecurity, nullptr)) {
            return Win::failed("failed to build the security descriptor of the attached disk", GetLastError());
        }

        ATTACH_VIRTUAL_DISK_PARAMETERS parameters = {};
        parameters.Version = ATTACH_VIRTUAL_DISK_VERSION_1;

        // No drive letters, since nothing on the disk is meant to be browsed.
        // Not permanent either: the attachment lasts as long as the handle does,
        // so a run that is killed outright leaves no disk attached behind it.
        //
        // A disk to write to is hidden from Plug and Play as well.
        // Windows would mount the guest's file systems before the disk can be taken offline, and a mount writes to them:
        // an NTFS volume then differs from the backup in blocks the restore never wrote.
        const auto base = ATTACH_VIRTUAL_DISK_FLAG_NO_DRIVE_LETTER;
        const auto flags = static_cast<ATTACH_VIRTUAL_DISK_FLAG>(
            base | (m_readOnly ? ATTACH_VIRTUAL_DISK_FLAG_READ_ONLY : kAttachNonPnp));

        DWORD code = virtdisk().attachVirtualDisk(m_handle.get(), pSecurity, flags, 0, &parameters, nullptr);

        // An older Windows turns down the flag.
        // A disk created by this run holds nothing to mount yet, so it can do without.
        const bool flagRefused = !m_readOnly && code == ERROR_INVALID_PARAMETER;
        m_hidden = !m_readOnly && !flagRefused;
        if (flagRefused && m_created) {
            code = virtdisk().attachVirtualDisk(m_handle.get(), pSecurity, base, 0, &parameters, nullptr);
        }
        LocalFree(pSecurity);

        if (code != ERROR_SUCCESS) {
            // The open shares the image with a running VM, even for writing, so
            // it is here that one holding the disk is found out.
            std::string hint = code == ERROR_SHARING_VIOLATION ? inUseHint() : "";
            if (flagRefused && !m_created) {
                hint = kCannotKeepUnmounted;
            }
            return Win::failed("failed to attach virtual disk '" + m_path + "'", code).withHint(std::move(hint));
        }
        m_attached = true;

        std::wstring physicalPath(MAX_PATH, L'\0');
        ULONG bytes = static_cast<ULONG>(physicalPath.size() * sizeof(wchar_t));
        DWORD pathError = virtdisk().getVirtualDiskPhysicalPath(m_handle.get(), &bytes, physicalPath.data());

        if (pathError == ERROR_INSUFFICIENT_BUFFER) {
            physicalPath.assign(bytes / sizeof(wchar_t) + 1, L'\0');
            bytes = static_cast<ULONG>(physicalPath.size() * sizeof(wchar_t));
            pathError = virtdisk().getVirtualDiskPhysicalPath(m_handle.get(), &bytes, physicalPath.data());
        }
        if (pathError != ERROR_SUCCESS) {
            return Win::failed("failed to find the disk '" + m_path + "' is attached as", pathError);
        }

        physicalPath.resize(wcsnlen(physicalPath.c_str(), physicalPath.size()));
        return openAttachedDisk(Win::narrow(physicalPath));
    }

    Disk::Error claimForWriting()
    {
        // No volumes are built on a hidden disk, and it has no state to be taken offline by.
        if (m_hidden) {
            return {};
        }

        // Left offline: the disk is detached as soon as the restore is done,
        // and bringing it online first would only have Windows mount the
        // restored file systems -- and write to them -- on the way out.
        return m_disk.claim(false);
    }

    const DiskGeometry& geometry() const override { return m_geometry; }

    Disk::Error dataRanges(std::vector<ByteRange>& ranges) override
    {
        ranges.clear();

        if (m_incremental) {
            ranges = m_changes;
            return {};
        }

        if (m_virtualSize == 0) {
            return {};
        }

        // A full backup reads what the disk has allocated, which the attached disk
        // tells for itself and its parents. One that does not tell is read whole:
        // unallocated blocks read as zeros and are not stored, so they cost time alone.
        if (!Win::allocatedRanges(m_devicePath, m_virtualSize, ranges)) {
            Disk::Detail::info("'" + m_path + "' does not tell which of its blocks are allocated, so all of it is read");
            ranges.assign(1, {0, m_virtualSize});
            return {};
        }

        uint64_t allocated = 0;
        for (const auto& range : ranges) {
            allocated += range.length;
        }
        Disk::Detail::info("'" + m_path + "' has " + std::to_string(allocated) + " of "
                           + std::to_string(m_virtualSize) + " bytes allocated");
        return {};
    }

    Disk::Error read(uint64_t offset, uint32_t length, void* pBuf) override
    {
        return m_disk.read(offset, length, pBuf);
    }

    Disk::Error write(uint64_t offset, uint32_t length, const void* pBuf) override
    {
        m_blank.wrote(offset, length);
        return m_disk.write(offset, length, pBuf);
    }

    Disk::Error writeZeros(uint64_t offset, uint64_t length) override
    {
        return Disk::Detail::writeZeroBuffers(*this, offset, m_blank.toWrite(offset, length), m_stop);
    }

    // The disk already has the geometry it was created with; a restore cannot
    // change it, and whether the two agree is the caller's to check.
    Disk::Error setImageSize(uint64_t) override { return {}; }

    Disk::Error finish() override
    {
        if (Disk::Error error = m_disk.flush(); !error.ok()) {
            return error;
        }

        // The restored data is in the image now. Anything that goes wrong
        // detaching it is worth a warning, but no reason to throw it away.
        m_finished = true;
        release();
        return {};
    }

private:
    const char* inUseHint() const { return m_readOnly ? kInUseForBackup : kInUseForRestore; }

    Disk::Error readGeometry()
    {
        GET_VIRTUAL_DISK_INFO info = {};
        ULONG size = sizeof(info);
        info.Version = GET_VIRTUAL_DISK_INFO_SIZE;

        const DWORD code =
            virtdisk().getVirtualDiskInformation(m_handle.get(), &size, &info, nullptr);
        if (code != ERROR_SUCCESS) {
            return Win::failed("failed to query the size of virtual disk '" + m_path + "'", code);
        }

        m_virtualSize = info.Size.VirtualSize;
        m_geometry.sectorSize = info.Size.SectorSize;

        // Everything below converts between bytes and sectors by dividing, so
        // a disk that reports no sector size has to be rejected here.
        if (m_geometry.sectorSize == 0 || m_virtualSize % m_geometry.sectorSize != 0) {
            return Disk::Error(ErrorCode::InvalidFormat,
                               "virtual disk '" + m_path + "' reports " + std::to_string(m_virtualSize)
                                   + " bytes in " + std::to_string(m_geometry.sectorSize) + "-byte sectors");
        }
        m_geometry.sectors = m_virtualSize / m_geometry.sectorSize;

        // A VHD may not answer this, and then its sectors are what it has.
        info = {};
        size = sizeof(info);
        info.Version = GET_VIRTUAL_DISK_INFO_VHD_PHYSICAL_SECTOR_SIZE;
        if (virtdisk().getVirtualDiskInformation(m_handle.get(), &size, &info, nullptr) == ERROR_SUCCESS) {
            m_geometry.phySectorSize = info.VhdPhysicalSectorSize;
        }
        if (m_geometry.phySectorSize == 0) {
            m_geometry.phySectorSize = m_geometry.sectorSize;
        }
        return {};
    }

    // The id comes back as a string of whatever length inside the structure,
    // so the buffer is grown to the size the call asks for.
    std::string readChangeTrackingId()
    {
        std::vector<uint8_t> buffer(sizeof(GET_VIRTUAL_DISK_INFO) + 256 * sizeof(wchar_t));
        DWORD error = ERROR_INSUFFICIENT_BUFFER;

        for (int attempt = 0; attempt < 2 && error == ERROR_INSUFFICIENT_BUFFER; ++attempt) {
            auto* pInfo = reinterpret_cast<GET_VIRTUAL_DISK_INFO*>(buffer.data());
            pInfo->Version = GET_VIRTUAL_DISK_INFO_CHANGE_TRACKING_STATE;

            ULONG size = static_cast<ULONG>(buffer.size());
            error = virtdisk().getVirtualDiskInformation(m_handle.get(), &size, pInfo, nullptr);

            if (error == ERROR_INSUFFICIENT_BUFFER && size > buffer.size()) {
                buffer.assign(size, 0);
            }
        }

        // Not answering at all -- a VHD, a Windows that predates the query --
        // is the same as tracking being off.
        const auto* pInfo = reinterpret_cast<const GET_VIRTUAL_DISK_INFO*>(buffer.data());
        if (error != ERROR_SUCCESS || !pInfo->ChangeTrackingState.Enabled) {
            return {};
        }

        const wchar_t* pId = pInfo->ChangeTrackingState.MostRecentId;
        const size_t room = (buffer.data() + buffer.size() - reinterpret_cast<const uint8_t*>(pId)) / sizeof(wchar_t);

        return Win::narrow(pId, wcsnlen(pId, room));
    }

    // Clipped to the disk and widened to whole sectors, since the attached disk takes nothing less.
    void addChange(uint64_t offset, uint64_t length)
    {
        if (length == 0 || offset >= m_virtualSize) {
            return;
        }

        const uint64_t sector = m_geometry.sectorSize;
        const uint64_t begin = offset - offset % sector;
        uint64_t end = std::min(offset + length, m_virtualSize);
        end = std::min((end + sector - 1) / sector * sector, m_virtualSize);

        m_changes.push_back({begin, end - begin});
    }

    // Widening to sectors can make neighbours overlap, and a range written to
    // the backup twice is a range restored twice; one pass in offset order
    // folds every overlap and every touching pair into one range.
    void mergeChanges()
    {
        std::sort(m_changes.begin(), m_changes.end(),
                  [](const ByteRange& left, const ByteRange& right) {
                      return left.offset < right.offset;
                  });

        std::vector<ByteRange> merged;
        for (const auto& range : m_changes) {
            if (!merged.empty() && range.offset <= merged.back().offset + merged.back().length) {
                ByteRange& last = merged.back();
                last.length = std::max(last.offset + last.length, range.offset + range.length) - last.offset;
            } else {
                merged.push_back(range);
            }
        }
        m_changes.swap(merged);
    }

    Disk::Error openAttachedDisk(const std::string& path)
    {
        Win::Handle handle;
        DWORD code = ERROR_SUCCESS;

        for (DWORD waited = 0;; waited += kSurfacePollMs) {
            code = Win::openDevice(path, !m_readOnly, handle);
            if (code == ERROR_SUCCESS
                || (code != ERROR_FILE_NOT_FOUND && code != ERROR_PATH_NOT_FOUND)
                || waited >= kSurfaceTimeoutMs) {
                break;
            }
            if (m_stop.stop_requested()) {
                return Disk::Detail::cancelled();
            }
            Sleep(kSurfacePollMs);
        }

        if (code != ERROR_SUCCESS) {
            return Win::failed("failed to open '" + path + "', the disk '" + m_path + "' is attached as", code);
        }

        if (Disk::Error error = m_disk.adopt(std::move(handle), path, !m_readOnly); !error.ok()) {
            return error;
        }
        m_devicePath = path;

        // Every offset the copy uses is an offset into the virtual disk, so the
        // device has to be that disk byte for byte.
        const DiskGeometry& device = m_disk.geometry();
        if (m_disk.size() != m_virtualSize || device.sectorSize != m_geometry.sectorSize) {
            return Disk::Error(ErrorCode::InvalidFormat,
                               "'" + m_path + "' is attached as '" + path + "', which holds "
                                   + std::to_string(m_disk.size()) + " bytes in "
                                   + std::to_string(device.sectorSize)
                                   + "-byte sectors, but the virtual disk holds " + std::to_string(m_virtualSize)
                                   + " bytes in " + std::to_string(m_geometry.sectorSize) + "-byte sectors");
        }

        Disk::Detail::info("Virtual disk '" + m_path + "' attached " + (m_readOnly ? "read-only " : "") + "as "
                           + path);
        return {};
    }

    // Closes the device, detaches the disk and closes it, in that order: the
    // detach waits on nothing else holding the device.
    void release()
    {
        if (const Disk::Error error = m_disk.close(); !error.ok()) {
            Disk::Detail::warn(Disk::Detail::describe(error));
        }

        if (m_attached) {
            m_attached = false;

            // The attachment is tied to the handle, so closing the handle below
            // detaches the disk anyway; a failure here only means that happens
            // a moment later.
            const DWORD error = virtdisk().detachVirtualDisk(m_handle.get(), DETACH_VIRTUAL_DISK_FLAG_NONE, 0);
            if (error != ERROR_SUCCESS) {
                Disk::Detail::warn("failed to detach virtual disk '" + m_path + "': " + Win::errorText(error));
            }
        }

        m_handle.close();

        // A disk this run created and did not finish holds part of a restore at
        // best. Nothing else knows it exists, so it goes, rather than be taken
        // later for the disk it was meant to become.
        if (m_created && !m_finished) {
            m_created = false;

            if (DeleteFileW(Win::widen(m_path).c_str())) {
                Disk::Detail::info("Removed the unfinished virtual disk '" + m_path + "'");
            } else {
                const DWORD error = GetLastError();
                Disk::Detail::warn("failed to remove the unfinished virtual disk '" + m_path
                                   + "': " + Win::errorText(error));
            }
        }
    }

    std::string m_path;
    std::string m_devicePath;
    bool m_readOnly = true;

    Win::Handle m_handle;
    bool m_attached = false;
    bool m_hidden = false;
    Win::RawDisk m_disk;

    DiskGeometry m_geometry;
    uint64_t m_virtualSize = 0;

    bool m_changeTracking = false;
    bool m_incremental = false;
    std::vector<ByteRange> m_changes;

    bool m_created = false;
    bool m_finished = false;
    Disk::Detail::BlankTail m_blank;
    std::stop_token m_stop;
};

// The \\server\share a UNC path starts with, which is what a connection is made
// to; empty for any other path. The long form \\?\UNC\server\share is the
// same share under another spelling.
std::wstring shareOf(const std::string& path)
{
    std::wstring wide = Win::widen(path);
    std::replace(wide.begin(), wide.end(), L'/', L'\\');

    const std::wstring longPrefix = L"\\\\?\\UNC\\";
    if (wide.size() > longPrefix.size()
        && _wcsnicmp(wide.c_str(), longPrefix.c_str(), longPrefix.size()) == 0) {
        wide = L"\\\\" + wide.substr(longPrefix.size());
    }

    // \\.\ and \\?\ name devices and local paths, not servers.
    if (wide.size() < 5 || wide[0] != L'\\' || wide[1] != L'\\' || wide[2] == L'.' || wide[2] == L'?'
        || wide[2] == L'\\') {
        return {};
    }

    const size_t server = wide.find(L'\\', 2);
    if (server == std::wstring::npos || server + 1 >= wide.size()) {
        return {};
    }

    const size_t share = wide.find(L'\\', server + 1);
    return share == std::wstring::npos ? wide : wide.substr(0, share);
}

//
// A connection to an SMB share made under credentials of the caller's choosing,
// held for as long as a disk on it is open.
//
// Not remembered (CONNECT_TEMPORARY) and given no drive letter: nothing of it
// is meant to outlast the run or to show up in anyone's Explorer. And only a
// connection this object made is dropped again -- one the host already had is
// somebody else's, and ending it would pull the share out from under them.
//
class ShareConnection
{
public:
    explicit ShareConnection(std::wstring share)
        : m_share(std::move(share))
    {}

    ~ShareConnection()
    {
        if (m_connected) {
            WNetCancelConnection2W(m_share.c_str(), 0, FALSE);
        }
    }

    ShareConnection(const ShareConnection&) = delete;
    ShareConnection& operator=(const ShareConnection&) = delete;

    Disk::Error connect(const Vhdx::ShareCredentials& credentials)
    {
        NETRESOURCEW resource = {};
        resource.dwType = RESOURCETYPE_DISK;
        resource.lpRemoteName = m_share.data();

        const std::wstring user = Win::widen(credentials.user);
        const std::wstring password = Win::widen(credentials.password);

        const DWORD code = WNetAddConnection2W(&resource, password.c_str(), user.c_str(), CONNECT_TEMPORARY);
        if (code == ERROR_SUCCESS) {
            m_connected = true;
            return {};
        }

        // Windows keeps one set of credentials per server, so a session opened
        // under another account has to go before this one can be.
        return Win::failed("failed to connect to '" + Win::narrow(m_share) + "' as '" + credentials.user + "'", code)
            .withHint(code == ERROR_SESSION_CREDENTIAL_CONFLICT ? kOtherAccount : "");
    }

private:
    std::wstring m_share;
    bool m_connected = false;
};

// Connects the share a remote path is on when credentials were given for it.
// Succeeds with `share` left empty when there is nothing to connect: a local path,
// or a remote one the process's own logon is to be used for.
Disk::Error connectShare(const std::string& path, const Vhdx::ShareCredentials& credentials,
                         std::shared_ptr<void>& share)
{
    share.reset();

    if (credentials.user.empty()) {
        return {};
    }

    std::wstring name = shareOf(path);
    if (name.empty()) {
        return {};
    }

    auto connection = std::make_shared<ShareConnection>(std::move(name));
    if (Disk::Error error = connection->connect(credentials); !error.ok()) {
        return error;
    }
    share = std::move(connection);
    return {};
}

// What either direction needs before it touches a disk.
Disk::Error prepare(const std::string& path, const Vhdx::ShareCredentials& credentials, const std::stop_token& stop,
                    std::shared_ptr<void>& share)
{
    if (stop.stop_requested()) {
        return Disk::Detail::cancelled();
    }
    if (Disk::Error error = checkElevated(path); !error.ok()) {
        return error;
    }
    if (Disk::Error error = VirtDisk::loadLibrary(); !error.ok()) {
        return error;
    }
    return connectShare(path, credentials, share);
}

} // namespace

bool Vhdx::isRemotePath(const std::string& path)
{
    return !shareOf(path).empty();
}

Vhdx::DiskReader::DiskReader() = default;
Vhdx::DiskReader::~DiskReader() = default;

Disk::Error Vhdx::DiskReader::open(const std::string& path, const std::string& changeId,
                                   const ShareCredentials& credentials)
{
    m_impl.reset();
    m_properties = {};

    if (Disk::Error error = prepare(path, credentials, m_stop, m_share); !error.ok()) {
        return error;
    }

    auto disk = std::make_unique<VirtualDisk>();
    disk->setStopToken(m_stop);
    if (Disk::Error error = disk->open(path, true); !error.ok()) {
        return error;
    }

    disk->readProperties(m_properties);

    if (!changeId.empty()) {
        if (Disk::Error error = disk->collectChanges(changeId); !error.ok()) {
            return error;
        }
    }
    if (Disk::Error error = disk->attach(); !error.ok()) {
        return error;
    }

    m_impl = std::move(disk);
    return {};
}

ABR_DISK_FORWARD_READER(Vhdx::DiskReader)

Vhdx::DiskWriter::DiskWriter() = default;
Vhdx::DiskWriter::~DiskWriter() = default;

Disk::Error Vhdx::DiskWriter::open(const std::string& path, bool keepExisting, const DiskGeometry& image,
                                   const ShareCredentials& credentials, const CreateOptions& layout)
{
    m_impl.reset();
    m_created = false;

    if (Disk::Error error = prepare(path, credentials, m_stop, m_share); !error.ok()) {
        return error;
    }

    auto disk = std::make_unique<VirtualDisk>();
    disk->setStopToken(m_stop);
    bool isNew = false;

    const DWORD attributes = GetFileAttributesW(Win::widen(path).c_str());

    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD code = GetLastError();

        if (code != ERROR_FILE_NOT_FOUND) {
            return Win::failed("failed to look up target '" + path + "'", code);
        }
        if (keepExisting) {
            return Disk::Error(ErrorCode::IoError,
                               "target '" + path + "' does not exist; restore the full backup to it first", code);
        }
        if (Disk::Error error = disk->create(path, image, layout); !error.ok()) {
            return error;
        }
        isNew = true;
    } else if (attributes & FILE_ATTRIBUTE_DIRECTORY) {
        return Disk::Error(ErrorCode::InvalidArgument, "target '" + path + "' is a directory");
    } else if (Disk::Error error = disk->open(path, false); !error.ok()) {
        return error;
    }

    // A stop that came while the disk was created, which Windows then finished all the same.
    if (m_stop.stop_requested()) {
        return Disk::Detail::cancelled();
    }
    if (Disk::Error error = disk->attach(); !error.ok()) {
        return error;
    }
    if (Disk::Error error = disk->claimForWriting(); !error.ok()) {
        return error;
    }

    m_impl = std::move(disk);
    m_created = isNew;
    return {};
}

ABR_DISK_FORWARD_WRITER(Vhdx::DiskWriter)

std::unique_ptr<IDiskReader> Vhdx::openReader(const std::string& path, const std::string& changeId,
                                              DiskProperties& properties, Disk::Error& error,
                                              const ShareCredentials& credentials)
{
    auto reader = std::make_unique<DiskReader>();
    error = reader->open(path, changeId, credentials);
    if (!error.ok()) {
        return nullptr;
    }
    properties = reader->properties();
    return reader;
}

std::unique_ptr<IDiskWriter> Vhdx::openWriter(const std::string& path, bool keepExisting,
                                              const DiskGeometry& image, bool& created, Disk::Error& error,
                                              const ShareCredentials& credentials, const CreateOptions& layout)
{
    created = false;

    auto writer = std::make_unique<DiskWriter>();
    error = writer->open(path, keepExisting, image, credentials, layout);
    if (!error.ok()) {
        return nullptr;
    }
    created = writer->created();
    return writer;
}
