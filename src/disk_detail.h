// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)
//
// What the exported classes share, and the per-host entry points behind them
//
#pragma once

#include <algorithm>

#include "disk_device.h"

namespace Disk::Detail
{
    // The file and device backends, one implementation per host: exactly one
    // of file_disk_posix.cpp and file_disk_windows.cpp is compiled. Null, with
    // the reason in `error`, when the open failed.
    std::unique_ptr<IDiskReader> openFileOrDevice(const std::string& path, Error& error);
    std::unique_ptr<IDiskWriter> openFileOrDevice(const std::string& path, bool keepExisting, Error& error);

    // One line for the sink of setMessageSink().
    void info(const std::string& message);
    void warn(const std::string& message);

    // An error as part of a warning, for a failure that no call can return any more.
    std::string describe(const Error& error);

    // What an exported class answers with before open() has succeeded. A
    // zeroed geometry is what "no fixed layout" already looks like to a
    // caller, and a transfer through a disk that is not open is a bug in the
    // caller worth an error rather than a null dereference.
    inline const DiskGeometry& noGeometry()
    {
        static const DiskGeometry geometry;
        return geometry;
    }

    inline Error notOpen(const char* what)
    {
        return Error(ErrorCode::InvalidArgument, std::string(what) + " on a disk that is not open");
    }

    inline Error cancelled()
    {
        return Error(ErrorCode::Cancelled, "stopped on request");
    }

    // Writes zeros where a target has no better way, a piece at a time so that a stop ends it soon.
    Error writeZeroBuffers(IDiskWriter& writer, uint64_t offset, uint64_t length, const std::stop_token& stop);

    //
    // Which part of a new target still reads as zeros, since nothing was written there yet.
    // Only the end of the last write is kept: a copy goes front to back, and what lies before it counts as written.
    //
    class BlankTail
    {
    public:
        explicit BlankTail(bool blank = false)
            : m_blank(blank)
        {}

        void wrote(uint64_t offset, uint64_t length) { m_written = std::max(m_written, offset + length); }

        // How much of a range that is to read as zeros has to be written, from its start on.
        uint64_t toWrite(uint64_t offset, uint64_t length) const
        {
            if (!m_blank) {
                return length;
            }
            return offset >= m_written ? 0 : std::min(length, m_written - offset);
        }

    private:
        bool m_blank;
        uint64_t m_written = 0;
    };
}

//
// The forwarding half of an exported reader or writer: every one of them holds its backend as m_impl and its
// stop token as m_stop, and answers through them.
// Spelled once here so that the classes cannot drift apart in what an unopened or a stopped one does.
//
#define ABR_DISK_FORWARD(what, call)               \
    if (!m_impl) {                                 \
        return Disk::Detail::notOpen(what);        \
    }                                              \
    if (m_stop.stop_requested()) {                 \
        return Disk::Detail::cancelled();          \
    }                                              \
    return m_impl->call

#define ABR_DISK_FORWARD_READER(Class)                                              \
    const DiskGeometry& Class::geometry() const                                     \
    {                                                                               \
        return m_impl ? m_impl->geometry() : Disk::Detail::noGeometry();            \
    }                                                                               \
    void Class::setStopToken(std::stop_token token)                                 \
    {                                                                               \
        m_stop = token;                                                             \
        if (m_impl) {                                                               \
            m_impl->setStopToken(std::move(token));                                 \
        }                                                                           \
    }                                                                               \
    Disk::Error Class::dataRanges(std::vector<ByteRange>& ranges)                   \
    {                                                                               \
        ABR_DISK_FORWARD("range query", dataRanges(ranges));                        \
    }                                                                               \
    Disk::Error Class::read(uint64_t offset, uint32_t length, void* pBuf)           \
    {                                                                               \
        ABR_DISK_FORWARD("read", read(offset, length, pBuf));                       \
    }

#define ABR_DISK_FORWARD_WRITER(Class)                                              \
    const DiskGeometry& Class::geometry() const                                     \
    {                                                                               \
        return m_impl ? m_impl->geometry() : Disk::Detail::noGeometry();            \
    }                                                                               \
    void Class::setStopToken(std::stop_token token)                                 \
    {                                                                               \
        m_stop = token;                                                             \
        if (m_impl) {                                                               \
            m_impl->setStopToken(std::move(token));                                 \
        }                                                                           \
    }                                                                               \
    Disk::Error Class::setImageSize(uint64_t byteSize)                              \
    {                                                                               \
        ABR_DISK_FORWARD("resize", setImageSize(byteSize));                         \
    }                                                                               \
    Disk::Error Class::write(uint64_t offset, uint32_t length, const void* pBuf)    \
    {                                                                               \
        ABR_DISK_FORWARD("write", write(offset, length, pBuf));                     \
    }                                                                               \
    Disk::Error Class::writeZeros(uint64_t offset, uint64_t length)                 \
    {                                                                               \
        ABR_DISK_FORWARD("write of zeros", writeZeros(offset, length));             \
    }                                                                               \
    Disk::Error Class::finish()                                                     \
    {                                                                               \
        ABR_DISK_FORWARD("finish", finish());                                       \
    }
