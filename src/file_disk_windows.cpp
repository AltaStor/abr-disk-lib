// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)
//
// File- and device-backed disk source/target, the Windows half
//
#include "disk_device.h"

#include <windows.h>

#include <winioctl.h>

#include <algorithm>

#include "disk_detail.h"
#include "win_disk.h"
#include "win_util.h"

namespace {

constexpr uint32_t kFileSectorSize = 512;

// How much of a file is zeroed with one call. A file that is not sparse gets zeros written, which takes its time,
// and a stop takes effect between the calls.
constexpr uint64_t kZeroPiece = uint64_t{256} << 20;

// A path spelled as a device -- \\.\PhysicalDrive1, \\.\E: -- rather than as a
// file. Only used to word a failure; what a handle actually is gets decided by
// asking it (see Win::deviceSize).
bool looksLikeDevice(const std::string& path)
{
    return path.rfind("\\\\.\\", 0) == 0;
}

// Raw disks and volumes are closed to anyone without a full administrator
// token, which is worth saying when that is why an open failed.
Disk::Error openFailure(const char* what, const std::string& path, DWORD code)
{
    Disk::Error error = Win::failed("failed to open " + std::string(what) + " '" + path + "'", code);
    if (code == ERROR_ACCESS_DENIED && looksLikeDevice(path) && !Win::isElevated()) {
        return std::move(error).withHint(
            "Disks and volumes can only be opened from an elevated (administrator) process.");
    }
    return error;
}

// Makes a file end at `size`, sparse from its old end on where the file system can.
bool setFileSize(HANDLE handle, uint64_t size)
{
    FILE_END_OF_FILE_INFO endOfFile = {};
    endOfFile.EndOfFile.QuadPart = static_cast<LONGLONG>(size);
    return SetFileInformationByHandle(handle, FileEndOfFileInfo, &endOfFile, sizeof(endOfFile)) != FALSE;
}

class FileHandleReader : public IDiskReader
{
public:
    Disk::Error open(Win::Handle handle, const std::string& path)
    {
        m_handle = std::move(handle);

        LARGE_INTEGER size = {};
        if (!GetFileSizeEx(m_handle.get(), &size)) {
            return Win::failed("failed to read the size of source '" + path + "'", GetLastError());
        }
        m_size = static_cast<uint64_t>(size.QuadPart);

        m_geometry.sectorSize = kFileSectorSize;
        m_geometry.phySectorSize = kFileSectorSize;
        m_geometry.sectors = (m_size + kFileSectorSize - 1) / kFileSectorSize;
        return {};
    }

    // No call here takes long enough to be worth interrupting.
    void setStopToken(std::stop_token) override {}

    const DiskGeometry& geometry() const override { return m_geometry; }

    Disk::Error dataRanges(std::vector<ByteRange>& ranges) override
    {
        ranges.clear();
        if (m_size > 0) {
            ranges.push_back({0, m_size});
        }
        return {};
    }

    Disk::Error read(uint64_t offset, uint32_t length, void* pBuf) override
    {
        const DWORD error = Win::readAt(m_handle.get(), offset, pBuf, length);
        if (error != ERROR_SUCCESS) {
            return Win::failed("failed to read " + std::to_string(length) + " bytes at offset "
                                   + std::to_string(offset),
                               error);
        }
        return {};
    }

private:
    Win::Handle m_handle;
    DiskGeometry m_geometry;
    uint64_t m_size = 0;
};

// A disk or a volume. The whole device is read: there is no allocation map to
// consult below a file system, so what is unused goes to backuplib as it is,
// and zeroed blocks are dropped there rather than stored.
class DeviceDiskReader : public IDiskReader
{
public:
    Disk::Error open(Win::Handle handle, const std::string& path)
    {
        return m_disk.adopt(std::move(handle), path, false);
    }

    void setStopToken(std::stop_token) override {}

    const DiskGeometry& geometry() const override { return m_disk.geometry(); }

    Disk::Error dataRanges(std::vector<ByteRange>& ranges) override
    {
        ranges.clear();
        if (m_disk.size() > 0) {
            ranges.push_back({0, m_disk.size()});
        }
        return {};
    }

    Disk::Error read(uint64_t offset, uint32_t length, void* pBuf) override
    {
        return m_disk.read(offset, length, pBuf);
    }

private:
    Win::RawDisk m_disk;
};

class FileHandleWriter : public IDiskWriter
{
public:
    Disk::Error open(Win::Handle handle, const std::string& path, bool keepExisting)
    {
        m_handle = std::move(handle);
        m_path = path;

        if (keepExisting) {
            return {};
        }

        // Emptied first, like any target a full restore is written to: only
        // what the backup holds is written, so whatever was there before would
        // otherwise survive in between.
        if (!setFileSize(m_handle.get(), 0)) {
            return Win::failed("failed to empty target '" + path + "'", GetLastError());
        }

        // Sparse, so that the gaps between the ranges a restore writes, and the
        // tail it sizes the file to, take no space until something writes them -- which is what
        // a file on Linux gets without asking.
        // A file system that cannot do it (FAT, exFAT) fills them with zeros instead, which
        // reads back the same.
        DWORD bytes = 0;
        DeviceIoControl(m_handle.get(), FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &bytes, nullptr);
        return {};
    }

    void setStopToken(std::stop_token token) override { m_stop = std::move(token); }

    Disk::Error setImageSize(uint64_t byteSize) override
    {
        m_imageSize = byteSize;
        return {};
    }

    const DiskGeometry& geometry() const override { return m_geometry; }

    Disk::Error write(uint64_t offset, uint32_t length, const void* pBuf) override
    {
        const DWORD error = Win::writeAt(m_handle.get(), offset, pBuf, length);
        if (error != ERROR_SUCCESS) {
            return Win::failed("failed to write to target '" + m_path + "'", error);
        }
        return {};
    }

    Disk::Error writeZeros(uint64_t offset, uint64_t length) override
    {
        uint64_t size = 0;
        if (Disk::Error error = readSize(size); !error.ok()) {
            return error;
        }

        // What lies past the end of a file reads as zeros once the file reaches that far, which finish() sees to.
        const uint64_t end = offset + length;
        m_zeroedTo = std::max(m_zeroedTo, end);

        // A piece ends on a multiple of its size, so that a sparse file gives back every whole unit in the range.
        for (const uint64_t last = std::min(end, size); offset < last;) {
            if (m_stop.stop_requested()) {
                return Disk::Detail::cancelled();
            }

            FILE_ZERO_DATA_INFORMATION zeros = {};
            const uint64_t next = std::min(last, (offset / kZeroPiece + 1) * kZeroPiece);
            zeros.FileOffset.QuadPart = static_cast<LONGLONG>(offset);
            zeros.BeyondFinalZero.QuadPart = static_cast<LONGLONG>(next);

            // A file system without this call gets the zeros written.
            DWORD bytes = 0;
            if (!DeviceIoControl(m_handle.get(), FSCTL_SET_ZERO_DATA, &zeros, sizeof(zeros), nullptr, 0, &bytes,
                                 nullptr)) {
                return Disk::Detail::writeZeroBuffers(*this, offset, last - offset, m_stop);
            }
            offset = next;
        }
        return {};
    }

    Disk::Error finish() override
    {
        if (!FlushFileBuffers(m_handle.get())) {
            return Win::failed("failed to flush target '" + m_path + "'", GetLastError());
        }

        uint64_t size = m_imageSize;
        if (size == 0) {
            if (Disk::Error error = readSize(size); !error.ok()) {
                return error;
            }
            if (m_zeroedTo <= size) {
                return {};
            }
            size = m_zeroedTo;
        }

        // Sized after the data is on disk. Growing it leaves a sparse tail; on
        // an incremental applied to an already sized file it changes nothing.
        if (!setFileSize(m_handle.get(), size)) {
            return Win::failed("failed to size target '" + m_path + "' to " + std::to_string(size) + " bytes",
                               GetLastError());
        }
        return {};
    }

private:
    Disk::Error readSize(uint64_t& size) const
    {
        LARGE_INTEGER value = {};
        if (!GetFileSizeEx(m_handle.get(), &value)) {
            return Win::failed("failed to read the size of target '" + m_path + "'", GetLastError());
        }
        size = static_cast<uint64_t>(value.QuadPart);
        return {};
    }

    Win::Handle m_handle;
    DiskGeometry m_geometry;
    std::string m_path;
    std::stop_token m_stop;
    uint64_t m_imageSize = 0;
    uint64_t m_zeroedTo = 0;
};

// A disk or a volume, with a layout of its own that the backup has to fit.
class DeviceDiskWriter : public IDiskWriter
{
public:
    Disk::Error open(Win::Handle handle, const std::string& path)
    {
        if (Disk::Error error = m_disk.adopt(std::move(handle), path, true); !error.ok()) {
            return error;
        }

        // A disk that was online is put back online afterwards, with the
        // restored partitions in place of the old ones.
        return m_disk.claim(true);
    }

    void setStopToken(std::stop_token token) override { m_stop = std::move(token); }

    const DiskGeometry& geometry() const override { return m_disk.geometry(); }

    // The device is as large as it is; whether the image fits it exactly is
    // the caller's to check against geometry() before it writes.
    Disk::Error setImageSize(uint64_t) override { return {}; }

    Disk::Error write(uint64_t offset, uint32_t length, const void* pBuf) override
    {
        return m_disk.write(offset, length, pBuf);
    }

    Disk::Error writeZeros(uint64_t offset, uint64_t length) override
    {
        return Disk::Detail::writeZeroBuffers(*this, offset, length, m_stop);
    }

    Disk::Error finish() override
    {
        if (Disk::Error error = m_disk.flush(); !error.ok()) {
            return error;
        }
        return m_disk.close();
    }

private:
    Win::RawDisk m_disk;
    std::stop_token m_stop;
};

} // namespace

std::unique_ptr<IDiskReader> Disk::Detail::openFileOrDevice(const std::string& path, Error& error)
{
    // Shared for writing too, so that a file some other process holds open can
    // still be read; keeping it still while it is backed up is the caller's
    // business, as it is on Linux.
    Win::Handle handle(CreateFileW(Win::widen(path).c_str(), GENERIC_READ,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                   OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!handle.valid()) {
        error = openFailure("source", path, GetLastError());
        return nullptr;
    }

    uint64_t size = 0;
    if (Win::deviceSize(handle.get(), size)) {
        auto reader = std::make_unique<DeviceDiskReader>();
        error = reader->open(std::move(handle), path);
        if (!error.ok()) {
            return nullptr;
        }
        return reader;
    }

    auto reader = std::make_unique<FileHandleReader>();
    error = reader->open(std::move(handle), path);
    if (!error.ok()) {
        return nullptr;
    }
    return reader;
}

std::unique_ptr<IDiskWriter> Disk::Detail::openFileOrDevice(const std::string& path, bool keepExisting, Error& error)
{
    const std::wstring widePath = Win::widen(path);

    // Opened as it is first, since only the open handle can tell a device from
    // a file, and a device is never created or emptied.
    Win::Handle handle(CreateFileW(widePath.c_str(), GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));

    if (!handle.valid()) {
        const DWORD code = GetLastError();

        if (code != ERROR_FILE_NOT_FOUND) {
            error = openFailure("target", path, code);
            return nullptr;
        }
        if (keepExisting) {
            error = Error(ErrorCode::IoError,
                          "target '" + path + "' does not exist; restore the full backup to it first", code);
            return nullptr;
        }

        *handle.put() = CreateFileW(widePath.c_str(), GENERIC_READ | GENERIC_WRITE,
                                    FILE_SHARE_READ, nullptr, CREATE_NEW, 0, nullptr);
        if (!handle.valid()) {
            error = openFailure("target", path, GetLastError());
            return nullptr;
        }
    }

    uint64_t size = 0;
    if (Win::deviceSize(handle.get(), size)) {
        auto writer = std::make_unique<DeviceDiskWriter>();
        error = writer->open(std::move(handle), path);
        if (!error.ok()) {
            return nullptr;
        }
        return writer;
    }

    auto writer = std::make_unique<FileHandleWriter>();
    error = writer->open(std::move(handle), path, keepExisting);
    if (!error.ok()) {
        return nullptr;
    }
    return writer;
}

bool Disk::deviceSectorSize(const std::string& path, uint32_t& logical, uint32_t& physical)
{
    // FILE_READ_ATTRIBUTES, not GENERIC_READ: the queries behind
    // Win::sectorSizes are informational and need no access to the data, while
    // opening a disk or a volume for reading needs an elevated token -- which
    // asking for a sector size has no business requiring.
    Win::Handle handle(CreateFileW(Win::widen(path).c_str(), FILE_READ_ATTRIBUTES,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!handle.valid()) {
        return false;
    }

    // A regular file opens just as happily and then answers neither query,
    // which is the false the caller wants: what a device is gets settled by
    // asking the handle, not by reading the name.
    return Win::sectorSizes(handle.get(), logical, physical);
}
