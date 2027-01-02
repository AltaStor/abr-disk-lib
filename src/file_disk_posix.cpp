// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)
//
// File- and block-device-backed disk source/target, the POSIX half
//
#include "disk_device.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__linux__)
#include <linux/fs.h>
#include <sys/ioctl.h>
#endif

#include <cerrno>
#include <filesystem>
#include <system_error>

#include "disk_detail.h"

namespace {

// What a plain file gets: a regular file has no geometry of its own, and 512 is
// the sector size every consumer of a raw image assumes.
constexpr uint32_t kFileSectorSize = 512;

// Logical and physical sector size of whatever backs path: the host's answer
// for a device, the convention above for a file. Worth asking rather than
// assuming because the backup records what this reports -- a 4Kn disk is 4096
// logical, a 512e one 512 over 4096, and a backup that claims 512 for either
// describes a disk it will then be refused a restore to.
void querySectorSize(const std::string& path, uint32_t& logical, uint32_t& physical)
{
    logical = kFileSectorSize;
    physical = kFileSectorSize;

    if (Disk::deviceSectorSize(path, logical, physical)) {
        return;
    }

    // A device the host would not describe keeps the file default, which is a
    // guess at that point and worth a warning, but no refusal: the query is as old
    // as the block layer's notion of a sector size. Telling the two apart for the
    // message needs no host call of its own; the standard library has it.
    std::error_code ec;
    if (std::filesystem::is_block_file(std::filesystem::path(path), ec)) {
        Disk::Detail::warn("cannot query the sector size of '" + path + "'; assuming "
                           + std::to_string(kFileSectorSize) + " bytes");
    }
}

// "what: No such file or directory", with errno as the error's system code.
Disk::Error systemError(const std::string& what, int code)
{
    return Disk::Error(Disk::ErrorCode::IoError, what + ": " + std::generic_category().message(code),
                       static_cast<uint64_t>(code));
}

// Owns a file descriptor and closes it once.
class Descriptor
{
public:
    Descriptor() = default;
    ~Descriptor() { close(); }

    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;

    // False, with the reason in errno, when the open failed.
    bool open(const std::string& path, int flags)
    {
        close();
        m_fd = ::open(path.c_str(), flags | O_CLOEXEC, 0666);
        return m_fd >= 0;
    }

    int get() const { return m_fd; }

private:
    void close()
    {
        if (m_fd >= 0) {
            ::close(m_fd);
            m_fd = -1;
        }
    }

    int m_fd = -1;
};

class FileReader final : public IDiskReader
{
public:
    Disk::Error open(const std::string& path)
    {
        if (!m_file.open(path, O_RDONLY)) {
            return systemError("failed to open source '" + path + "'", errno);
        }

        // Where the end is, for a file and for a device alike.
        const off_t size = ::lseek(m_file.get(), 0, SEEK_END);
        if (size < 0) {
            return systemError("failed to read the size of source '" + path + "'", errno);
        }
        m_size = static_cast<uint64_t>(size);

        querySectorSize(path, m_geometry.sectorSize, m_geometry.phySectorSize);
        m_geometry.sectors = (m_size + m_geometry.sectorSize - 1) / m_geometry.sectorSize;
        return {};
    }

    // A read of a file is not waited for in steps, so the exported class looks at the token before each one.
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
        auto* pBytes = static_cast<char*>(pBuf);
        for (uint32_t done = 0; done < length;) {
            const ssize_t count = ::pread(m_file.get(), pBytes + done, length - done,
                                          static_cast<off_t>(offset + done));
            if (count < 0 && errno == EINTR) {
                continue;
            }
            if (count <= 0) {
                const int code = errno;
                const std::string what =
                    "failed to read " + std::to_string(length) + " bytes at offset " + std::to_string(offset);
                return count < 0 ? systemError(what, code)
                                 : Disk::Error(Disk::ErrorCode::IoError, what + ": past the end of the source");
            }
            done += static_cast<uint32_t>(count);
        }
        return {};
    }

private:
    Descriptor m_file;
    DiskGeometry m_geometry;
    uint64_t m_size = 0;
};

class FileWriter final : public IDiskWriter
{
public:
    Disk::Error open(const std::string& path, bool keepExisting)
    {
        m_path = path;

        // An incremental is applied on top of a restored full, which emptying the file would wipe.
        if (!m_file.open(path, O_WRONLY | (keepExisting ? 0 : O_CREAT | O_TRUNC))) {
            const int code = errno;
            if (keepExisting && code == ENOENT) {
                return Disk::Error(Disk::ErrorCode::IoError,
                                   "target '" + path + "' does not exist; restore the full backup to it first",
                                   static_cast<uint64_t>(code));
            }
            return systemError("failed to open target '" + path + "'", code);
        }

        struct stat status = {};
        if (::fstat(m_file.get(), &status) != 0) {
            return systemError("failed to look up target '" + path + "'", errno);
        }
        m_isFile = S_ISREG(status.st_mode);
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
        const auto* pBytes = static_cast<const char*>(pBuf);
        for (uint32_t done = 0; done < length;) {
            const ssize_t count = ::pwrite(m_file.get(), pBytes + done, length - done,
                                           static_cast<off_t>(offset + done));
            if (count < 0 && errno == EINTR) {
                continue;
            }
            if (count <= 0) {
                return systemError("failed to write to target '" + m_path + "'", count < 0 ? errno : ENOSPC);
            }
            done += static_cast<uint32_t>(count);
        }
        return {};
    }

    Disk::Error writeZeros(uint64_t offset, uint64_t length) override
    {
        if (m_isFile) {
            // What lies past the end of a file reads as zeros once the file reaches that far, which finish() sees to.
            struct stat status = {};
            if (::fstat(m_file.get(), &status) != 0) {
                return systemError("failed to read the size of target '" + m_path + "'", errno);
            }
            const auto size = static_cast<uint64_t>(status.st_size);
            m_zeroedTo = std::max(m_zeroedTo, offset + length);
            length = offset < size ? std::min(length, size - offset) : 0;
        }
        if (length == 0) {
            return {};
        }
#if defined(__linux__)
        // A hole in a file, and on a disk the blocks given back or zeroed by the device itself, where it can.
        // Refused by a file system without holes, a device without such a command, or for part of a sector.
        if (::fallocate(m_file.get(), FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, static_cast<off_t>(offset),
                        static_cast<off_t>(length)) == 0) {
            return {};
        }
#endif
        return Disk::Detail::writeZeroBuffers(*this, offset, length, m_stop);
    }

    Disk::Error finish() override
    {
        // A device is as large as it is; whether the image fits is the caller's to have checked.
        if (!m_isFile) {
            return {};
        }

        // Sized after the data is written. The result is sparse: the tail costs nothing until something writes to it.
        uint64_t size = m_imageSize;
        if (size == 0) {
            struct stat status = {};
            if (::fstat(m_file.get(), &status) != 0) {
                return systemError("failed to read the size of target '" + m_path + "'", errno);
            }
            if (m_zeroedTo <= static_cast<uint64_t>(status.st_size)) {
                return {};
            }
            size = m_zeroedTo;
        }

        while (::ftruncate(m_file.get(), static_cast<off_t>(size)) != 0) {
            if (errno != EINTR) {
                return systemError("failed to size target '" + m_path + "' to " + std::to_string(size) + " bytes",
                                   errno);
            }
        }
        return {};
    }

private:
    Descriptor m_file;
    DiskGeometry m_geometry;
    std::string m_path;
    std::stop_token m_stop;
    bool m_isFile = true;
    uint64_t m_imageSize = 0;
    uint64_t m_zeroedTo = 0;
};

} // namespace

std::unique_ptr<IDiskReader> Disk::Detail::openFileOrDevice(const std::string& path, Error& error)
{
    auto reader = std::make_unique<FileReader>();
    error = reader->open(path);
    if (!error.ok()) {
        return nullptr;
    }
    return reader;
}

std::unique_ptr<IDiskWriter> Disk::Detail::openFileOrDevice(const std::string& path, bool keepExisting, Error& error)
{
    auto writer = std::make_unique<FileWriter>();
    error = writer->open(path, keepExisting);
    if (!error.ok()) {
        return nullptr;
    }
    return writer;
}

bool Disk::deviceSectorSize([[maybe_unused]] const std::string& path,
                            [[maybe_unused]] uint32_t& logical,
                            [[maybe_unused]] uint32_t& physical)
{
#if defined(__linux__)
    // O_NONBLOCK because this descriptor only ever carries the two ioctls --
    // nothing is read through it -- and opening a removable or an unreachable
    // device must not hang here. A regular file opens just as happily and then
    // answers ENOTTY below, which is the no this is looking for.
    const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }

    int value = 0;
    const bool known = ::ioctl(fd, BLKSSZGET, &value) == 0 && value > 0;
    if (known) {
        logical = static_cast<uint32_t>(value);

        // A device that reports a logical size but no physical one is described
        // by the one it did report, not by a size nobody asked for.
        physical = logical;
        if (::ioctl(fd, BLKPBSZGET, &value) == 0 && value > 0) {
            physical = static_cast<uint32_t>(value);
        }
    }
    ::close(fd);
    return known;
#else
    // Every other POSIX host spells this its own way -- DIOCGSECTORSIZE on the
    // BSDs, DKIOCGETBLOCKSIZE on macOS -- and the library is not built for one
    // yet, so there is nothing to ask with until it is. The caller's own
    // default stands in the meantime.
    return false;
#endif
}
