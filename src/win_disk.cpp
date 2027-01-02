// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)
//
// Raw access to disk and volume devices
//
#include "win_disk.h"

#include <windows.h>

#include <winioctl.h>

#include <algorithm>
#include <cstring>

#include "disk_detail.h"

namespace {

using Disk::ErrorCode;

// winioctl.h has these from the Windows 7 SDK on, but MinGW-w64's does not, so
// the tool carries its own copy under names that cannot collide with either.
constexpr DWORD kIoctlDiskGetDiskAttributes =
    CTL_CODE(IOCTL_DISK_BASE, 0x003c, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr DWORD kIoctlDiskSetDiskAttributes =
    CTL_CODE(IOCTL_DISK_BASE, 0x003d, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS);

constexpr DWORDLONG kDiskAttributeOffline = 0x0000000000000001;

struct GetDiskAttributes {
    DWORD Version;
    DWORD Reserved1;
    DWORDLONG Attributes;
};

struct SetDiskAttributes {
    DWORD Version;
    BOOLEAN Persist;
    BYTE Reserved1[3];
    DWORDLONG Attributes;
    DWORDLONG AttributesMask;
    DWORD Reserved2[4];
};

static_assert(sizeof(GetDiskAttributes) == 16, "GET_DISK_ATTRIBUTES layout");
static_assert(sizeof(SetDiskAttributes) == 40, "SET_DISK_ATTRIBUTES layout");

// The question which slabs of a disk are allocated, and the head of its answer. A slab is the unit a disk allocates in,
// the block size of a virtual disk.
constexpr DWORD kIoctlManageDataSetAttributes =
    CTL_CODE(IOCTL_STORAGE_BASE, 0x0501, METHOD_BUFFERED, FILE_WRITE_ACCESS);
constexpr DWORD kDsmActionAllocation = 0x80000005;

struct AllocationQuery {
    DWORD Size;
    DWORD Action;
    DWORD Flags;
    DWORD ParameterBlockOffset;
    DWORD ParameterBlockLength;
    DWORD DataSetRangesOffset;
    DWORD DataSetRangesLength;
    DWORD Padding;
    DWORDLONG StartingOffset;
    DWORDLONG LengthInBytes;
};

struct ManageDataSetOutput {
    DWORD Size;
    DWORD Action;
    DWORD Flags;
    DWORD OperationStatus;
    DWORD ExtendedError;
    DWORD TargetDetailedError;
    DWORD ReservedStatus;
    DWORD OutputBlockOffset;
    DWORD OutputBlockLength;
};

struct ProvisioningState {
    DWORD Size;
    DWORD Version;
    DWORDLONG SlabSizeInBytes;
    DWORD SlabOffsetDeltaInBytes;
    DWORD SlabAllocationBitMapBitCount;
    DWORD SlabAllocationBitMapLength;
};

static_assert(sizeof(AllocationQuery) == 48, "DEVICE_MANAGE_DATA_SET_ATTRIBUTES with one range layout");
static_assert(sizeof(ManageDataSetOutput) == 36, "DEVICE_MANAGE_DATA_SET_ATTRIBUTES_OUTPUT layout");
static_assert(offsetof(ProvisioningState, SlabAllocationBitMapLength) == 24,
              "DEVICE_DATA_SET_LB_PROVISIONING_STATE layout");

// The bitmap follows the fixed part of the state, with no padding in between.
constexpr size_t kBitmapOffset = 28;

// How much of a disk one question is about, and the room for its answer. Windows refuses a question whose answer does
// not fit, so the room is four times what the smallest slab, 512 KiB, takes for it.
constexpr uint64_t kAllocationQuestionSize = uint64_t{1} << 40;
constexpr size_t kAllocationAnswerSize = 1024 * 1024;

// Buffers are allocated in whole megabytes, so the copy loops' 4 MiB chunks and
// the few sizes around them share one allocation instead of each growing it.
constexpr uint32_t kBufferGranularity = 1024 * 1024;

bool control(HANDLE handle, DWORD code, const void* pIn = nullptr, DWORD inSize = 0,
             void* pOut = nullptr, DWORD outSize = 0)
{
    DWORD bytes = 0;
    return DeviceIoControl(handle, code, const_cast<void*>(pIn), inSize, pOut, outSize, &bytes, nullptr) != FALSE;
}

// A control code that answers with one fixed-size structure.
template <typename Out>
bool query(HANDLE handle, DWORD code, Out& out, const void* pIn = nullptr, DWORD inSize = 0)
{
    return control(handle, code, pIn, inSize, &out, sizeof(out));
}

// A volume answers for the extents it occupies on its disks; a disk has none.
// A volume spread over more extents than one fits reports that as
// ERROR_MORE_DATA, which is still an answer.
bool isVolume(HANDLE handle)
{
    VOLUME_DISK_EXTENTS extents = {};
    return query(handle, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, extents)
        || GetLastError() == ERROR_MORE_DATA;
}

void addRange(std::vector<ByteRange>& ranges, uint64_t begin, uint64_t end)
{
    if (begin >= end) {
        return;
    }
    if (!ranges.empty() && ranges.back().offset + ranges.back().length == begin) {
        ranges.back().length += end - begin;
    } else {
        ranges.push_back({begin, end - begin});
    }
}

bool setOffline(HANDLE handle, bool offline)
{
    SetDiskAttributes attributes = {};
    attributes.Version = sizeof(attributes);

    // Not persisted: the state is gone with the next reboot, or with the device
    // itself when it is a virtual disk that is about to be detached, so nothing
    // this tool does can leave a disk offline for good.
    attributes.Persist = FALSE;
    attributes.Attributes = offline ? kDiskAttributeOffline : 0;
    attributes.AttributesMask = kDiskAttributeOffline;

    return control(handle, kIoctlDiskSetDiskAttributes, &attributes, sizeof(attributes));
}

} // namespace

DWORD Win::openDevice(const std::string& path, bool writable, Handle& handle)
{
    // Shared both ways, since the storage stack and whatever else looks at the
    // device keep handles of their own; what keeps them from writing to it
    // underneath a restore is RawDisk::claim, not the share mode.
    *handle.put() = CreateFileW(widen(path).c_str(),
                                GENERIC_READ | (writable ? GENERIC_WRITE : 0),
                                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                FILE_FLAG_NO_BUFFERING | (writable ? FILE_FLAG_WRITE_THROUGH : 0),
                                nullptr);
    return handle.valid() ? ERROR_SUCCESS : GetLastError();
}

bool Win::deviceSize(HANDLE handle, uint64_t& size)
{
    // Only disks and volumes answer this; a file system turns it down for a
    // file, which is how a device is told from a file whatever it is called.
    GET_LENGTH_INFORMATION length = {};
    if (!query(handle, IOCTL_DISK_GET_LENGTH_INFO, length)) {
        return false;
    }
    size = static_cast<uint64_t>(length.Length.QuadPart);
    return true;
}

bool Win::allocatedRanges(const std::string& path, uint64_t size, std::vector<ByteRange>& ranges)
{
    ranges.clear();

    // The control code asks for a handle that may write, though this action only
    // reads, so it gets one of its own that is closed with the answer.
    Handle handle;
    if (openDevice(path, true, handle) != ERROR_SUCCESS) {
        return false;
    }

    std::vector<uint8_t> answer(kAllocationAnswerSize);
    std::vector<ByteRange> found;
    uint64_t offset = 0;

    while (offset < size) {
        AllocationQuery question = {};
        question.Size = offsetof(AllocationQuery, Padding);
        question.Action = kDsmActionAllocation;
        question.DataSetRangesOffset = offsetof(AllocationQuery, StartingOffset);
        question.DataSetRangesLength = sizeof(question) - offsetof(AllocationQuery, StartingOffset);
        question.StartingOffset = offset;
        question.LengthInBytes = std::min(size - offset, kAllocationQuestionSize);

        DWORD bytes = 0;
        if (!DeviceIoControl(handle.get(), kIoctlManageDataSetAttributes, &question, sizeof(question),
                             answer.data(), static_cast<DWORD>(answer.size()), &bytes, nullptr)) {
            return false;
        }

        ManageDataSetOutput head = {};
        ProvisioningState state = {};
        if (bytes < sizeof(head)) {
            return false;
        }
        std::memcpy(&head, answer.data(), sizeof(head));
        if (head.OperationStatus != ERROR_SUCCESS || head.OutputBlockOffset < sizeof(head)
            || static_cast<uint64_t>(head.OutputBlockOffset) + kBitmapOffset > bytes) {
            return false;
        }
        std::memcpy(&state, answer.data() + head.OutputBlockOffset, kBitmapOffset);

        const uint8_t* pBitmap = answer.data() + head.OutputBlockOffset + kBitmapOffset;
        const uint64_t slab = state.SlabSizeInBytes;
        const uint64_t bits = std::min<uint64_t>(state.SlabAllocationBitMapBitCount,
                                                 (bytes - head.OutputBlockOffset - kBitmapOffset) * uint64_t{8});
        if (slab == 0 || bits == 0) {
            break;
        }

        // The first slab may begin after the offset asked about.
        uint64_t begin = std::min(offset + state.SlabOffsetDeltaInBytes, size);
        addRange(found, offset, begin);
        for (uint64_t bit = 0; bit < bits && begin < size; ++bit) {
            const uint64_t end = slab < size - begin ? begin + slab : size;
            if (pBitmap[bit / 8] & (1u << (bit % 8))) {
                addRange(found, begin, end);
            }
            begin = end;
        }
        offset = begin;
    }

    addRange(found, offset, size);
    ranges.swap(found);
    return true;
}

Win::RawDisk::~RawDisk()
{
    if (const Disk::Error error = close(); !error.ok()) {
        Disk::Detail::warn(Disk::Detail::describe(error));
    }

    if (m_pBuffer) {
        VirtualFree(m_pBuffer, 0, MEM_RELEASE);
    }
}

Disk::Error Win::RawDisk::adopt(Handle handle, const std::string& path, bool writable)
{
    m_handle = std::move(handle);
    m_path = path;

    if (!deviceSize(m_handle.get(), m_size)) {
        return failed("'" + path + "' is not a disk or a volume", GetLastError());
    }

    // A device that answers neither query keeps the 512 every consumer of a
    // raw image assumes. The POSIX half asks the same question of its own
    // host, in Disk::deviceSectorSize.
    m_geometry.sectorSize = 512;
    m_geometry.phySectorSize = 512;
    Win::sectorSizes(m_handle.get(), m_geometry.sectorSize, m_geometry.phySectorSize);

    m_geometry.sectors = m_size / m_geometry.sectorSize;
    m_isVolume = isVolume(m_handle.get());

    // Nothing checks a read-only handle further, but a device reached through
    // a write handle is about to be restored onto, and a size that is not a
    // whole number of sectors means the geometry above is not to be trusted.
    if (writable && m_size % m_geometry.sectorSize != 0) {
        return Disk::Error(ErrorCode::InvalidFormat,
                           "'" + path + "' holds " + std::to_string(m_size)
                               + " bytes, which is not a whole number of " + std::to_string(m_geometry.sectorSize)
                               + "-byte sectors");
    }
    return {};
}

Disk::Error Win::RawDisk::claim(bool giveBack)
{
    if (m_isVolume) {
        // The lock is what fails while files are open on the volume, so it is
        // taken first: dismounting without it would pull the file system out
        // from under whoever has them open.
        if (!control(m_handle.get(), FSCTL_LOCK_VOLUME)) {
            const DWORD error = GetLastError();
            return Disk::Error(ErrorCode::IoError,
                               "failed to lock volume '" + m_path + "' for the restore: " + errorText(error)
                                   + "; close whatever has files open on it",
                               error);
        }
        m_locked = true;

        if (!control(m_handle.get(), FSCTL_DISMOUNT_VOLUME)) {
            return failed("failed to dismount volume '" + m_path + "'", GetLastError());
        }
        return {};
    }

    GetDiskAttributes current = {};
    if (!query(m_handle.get(), kIoctlDiskGetDiskAttributes, current)) {
        return failed("failed to read the attributes of disk '" + m_path + "'", GetLastError());
    }

    if (current.Attributes & kDiskAttributeOffline) {
        return {};
    }

    // Refused for the disk Windows runs from and for one holding a page file,
    // which is as it should be: neither is a restore target.
    if (!setOffline(m_handle.get(), true)) {
        return failed("failed to take disk '" + m_path + "' offline for the restore", GetLastError());
    }
    m_giveBackOnline = giveBack;
    return {};
}

Disk::Error Win::RawDisk::checkAlignment(const char* op, uint64_t offset, uint32_t length) const
{
    if (offset % m_geometry.sectorSize != 0 || length % m_geometry.sectorSize != 0) {
        return Disk::Error(ErrorCode::InvalidArgument,
                           "unaligned disk " + std::string(op) + " of " + std::to_string(length)
                               + " bytes at offset " + std::to_string(offset) + " (sector size "
                               + std::to_string(m_geometry.sectorSize) + ")");
    }
    return {};
}

Disk::Error Win::RawDisk::reserve(uint32_t length)
{
    if (length <= m_bufferSize) {
        return {};
    }

    if (m_pBuffer) {
        VirtualFree(m_pBuffer, 0, MEM_RELEASE);
        m_pBuffer = nullptr;
        m_bufferSize = 0;
    }

    // Page aligned, which covers the alignment any storage adapter asks for.
    const uint32_t size = (length + kBufferGranularity - 1) / kBufferGranularity * kBufferGranularity;
    m_pBuffer = VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!m_pBuffer) {
        return failed("failed to allocate a " + std::to_string(size) + "-byte transfer buffer", GetLastError());
    }
    m_bufferSize = size;
    return {};
}

Disk::Error Win::RawDisk::read(uint64_t offset, uint32_t length, void* pBuf)
{
    if (Disk::Error error = checkAlignment("read", offset, length); !error.ok()) {
        return error;
    }
    if (Disk::Error error = reserve(length); !error.ok()) {
        return error;
    }

    const DWORD error = readAt(m_handle.get(), offset, m_pBuffer, length);
    if (error != ERROR_SUCCESS) {
        return failed("failed to read " + std::to_string(length) + " bytes at offset " + std::to_string(offset)
                          + " of '" + m_path + "'",
                      error);
    }

    std::memcpy(pBuf, m_pBuffer, length);
    return {};
}

Disk::Error Win::RawDisk::write(uint64_t offset, uint32_t length, const void* pBuf)
{
    if (Disk::Error error = checkAlignment("write", offset, length); !error.ok()) {
        return error;
    }
    if (Disk::Error error = reserve(length); !error.ok()) {
        return error;
    }

    std::memcpy(m_pBuffer, pBuf, length);

    const DWORD error = writeAt(m_handle.get(), offset, m_pBuffer, length);
    if (error != ERROR_SUCCESS) {
        return failed("failed to write " + std::to_string(length) + " bytes at offset " + std::to_string(offset)
                          + " of '" + m_path + "'",
                      error);
    }
    return {};
}

Disk::Error Win::RawDisk::flush()
{
    if (!FlushFileBuffers(m_handle.get())) {
        return failed("failed to flush '" + m_path + "'", GetLastError());
    }
    return {};
}

Disk::Error Win::RawDisk::close()
{
    if (!m_handle.valid()) {
        return {};
    }

    Disk::Error result;

    if (m_giveBackOnline) {
        m_giveBackOnline = false;

        if (setOffline(m_handle.get(), false)) {
            // Online again, the disk is read afresh, restored partition table
            // included, rather than as it was before the restore.
            control(m_handle.get(), IOCTL_DISK_UPDATE_PROPERTIES);
        } else {
            const DWORD error = GetLastError();
            result = Disk::Error(ErrorCode::IoError,
                                 "failed to put disk '" + m_path + "' back online: " + errorText(error)
                                     + "; bring it online in Disk Management",
                                 error);
        }
    }

    // Closing the handle would release the lock too; saying so explicitly
    // keeps the order of the two obvious.
    if (m_locked) {
        m_locked = false;
        control(m_handle.get(), FSCTL_UNLOCK_VOLUME);
    }

    m_handle.close();
    return result;
}
