// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)
//
// File- and device-backed disk source/target: the exported classes, and what every backend shares
//
#include "disk_device.h"

#include <mutex>

#include "disk_detail.h"

namespace {

// How much one write of zeros carries.
constexpr uint64_t kZeroPiece = 1024 * 1024;

std::mutex g_sinkMutex;
std::shared_ptr<const Disk::MessageSink> g_sink;

void send(Disk::MessageLevel level, const std::string& message)
{
    // Copied out of the lock, so that a sink may take its time and even replace itself.
    std::shared_ptr<const Disk::MessageSink> sink;
    {
        const std::lock_guard lock(g_sinkMutex);
        sink = g_sink;
    }
    if (sink) {
        (*sink)(level, message);
    }
}

} // namespace

void Disk::setMessageSink(MessageSink sink)
{
    auto next = sink ? std::make_shared<const MessageSink>(std::move(sink)) : nullptr;
    const std::lock_guard lock(g_sinkMutex);
    g_sink = std::move(next);
}

void Disk::Detail::info(const std::string& message)
{
    send(MessageLevel::Info, message);
}

void Disk::Detail::warn(const std::string& message)
{
    send(MessageLevel::Warning, message);
}

std::string Disk::Detail::describe(const Error& error)
{
    return error.hint().empty() ? error.message() : error.message() + "; " + error.hint();
}

Disk::Error Disk::Detail::writeZeroBuffers(IDiskWriter& writer, uint64_t offset, uint64_t length,
                                           const std::stop_token& stop)
{
    static const std::vector<uint8_t> zeros(kZeroPiece);

    for (uint64_t done = 0; done < length;) {
        if (stop.stop_requested()) {
            return cancelled();
        }
        const auto count = static_cast<uint32_t>(std::min(length - done, kZeroPiece));
        if (Error error = writer.write(offset + done, count, zeros.data()); !error.ok()) {
            return error;
        }
        done += count;
    }
    return {};
}

FileDiskReader::FileDiskReader() = default;
FileDiskReader::~FileDiskReader() = default;

Disk::Error FileDiskReader::open(const std::string& path)
{
    m_impl.reset();
    if (m_stop.stop_requested()) {
        return Disk::Detail::cancelled();
    }
    Disk::Error error;
    m_impl = Disk::Detail::openFileOrDevice(path, error);
    setStopToken(m_stop);
    return error;
}

ABR_DISK_FORWARD_READER(FileDiskReader)

FileDiskWriter::FileDiskWriter() = default;
FileDiskWriter::~FileDiskWriter() = default;

Disk::Error FileDiskWriter::open(const std::string& path, bool keepExisting)
{
    m_impl.reset();
    if (m_stop.stop_requested()) {
        return Disk::Detail::cancelled();
    }
    Disk::Error error;
    m_impl = Disk::Detail::openFileOrDevice(path, keepExisting, error);
    setStopToken(m_stop);
    return error;
}

ABR_DISK_FORWARD_WRITER(FileDiskWriter)

std::unique_ptr<IDiskReader> openFileReader(const std::string& path, Disk::Error& error)
{
    auto reader = std::make_unique<FileDiskReader>();
    error = reader->open(path);
    if (!error.ok()) {
        return nullptr;
    }
    return reader;
}

std::unique_ptr<IDiskWriter> openFileWriter(const std::string& path, bool keepExisting, Disk::Error& error)
{
    auto writer = std::make_unique<FileDiskWriter>();
    error = writer->open(path, keepExisting);
    if (!error.ok()) {
        return nullptr;
    }
    return writer;
}

// Decided by the build, which defines each macro on this library's target when
// the backend is compiled in.
bool Disk::hasVhdx()
{
#ifdef ABR_DISK_HAVE_VHDX
    return true;
#else
    return false;
#endif
}

bool Disk::hasVddk()
{
#ifdef ABR_DISK_HAVE_VDDK
    return true;
#else
    return false;
#endif
}

bool Disk::hasSoap()
{
#ifdef ABR_DISK_HAVE_SOAP
    return true;
#else
    return false;
#endif
}

bool Disk::hasNbd()
{
#ifdef ABR_DISK_HAVE_NBD
    return true;
#else
    return false;
#endif
}
