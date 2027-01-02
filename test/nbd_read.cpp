// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)
//
// Test helper for nbd-selftest.sh: reads an NBD export with Nbd::DiskReader, prints the context, the geometry and the
// ranges, and writes what it read into a sparse image of the export's size.
//
//   abr-disk-nbd-read SERVER EXPORT|- BITMAP|- OUTPUT [--discard] [--rate BYTES_PER_SECOND] [--stop-after MS]
//
// Ends with 1 when something failed, and with 3 when it was stopped.
//
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "disk_device.h"
#include "nbd_disk.h"

namespace {

constexpr uint32_t kChunk = 4 * 1024 * 1024;

int usage()
{
    std::cerr << "Usage: abr-disk-nbd-read SERVER EXPORT|- BITMAP|- OUTPUT [--discard] [--rate BYTES_PER_SECOND] "
                 "[--stop-after MS]\n";
    return 2;
}

int failed(const Disk::Error& error)
{
    std::cerr << "Error: " << error.message() << "\n";
    return error.code() == Disk::ErrorCode::Cancelled ? 3 : 1;
}

} // namespace

int main(int argc, char* argv[])
{
    if (argc < 5) {
        return usage();
    }

    Nbd::ReaderParams params;
    std::chrono::milliseconds stopAfter{0};
    params.server = argv[1];
    if (std::string(argv[2]) != "-") {
        params.exportName = argv[2];
    }
    if (std::string(argv[3]) != "-") {
        params.bitmap = argv[3];
    }
    for (int i = 5; i < argc; ++i) {
        const std::string option = argv[i];
        if (option == "--discard") {
            params.discard = true;
        } else if (option == "--rate" && i + 1 < argc) {
            params.bytesPerSecond = std::stoull(argv[++i]);
        } else if (option == "--stop-after" && i + 1 < argc) {
            stopAfter = std::chrono::milliseconds(std::stoull(argv[++i]));
        } else {
            return usage();
        }
    }

    Disk::setMessageSink([](Disk::MessageLevel level, std::string_view message) {
        std::cerr << (level == Disk::MessageLevel::Warning ? "Warning: " : "") << message << "\n";
    });

    Nbd::DiskReader reader;
    std::jthread stopper;
    if (stopAfter.count() != 0) {
        std::stop_source stop;
        reader.setStopToken(stop.get_token());
        stopper = std::jthread([stop, stopAfter](std::stop_token ended) mutable {
            std::mutex mutex;
            std::condition_variable_any wake;
            std::unique_lock lock(mutex);
            wake.wait_for(lock, ended, stopAfter, [] { return false; });
            stop.request_stop();
        });
    }

    std::vector<ByteRange> ranges;
    if (Disk::Error error = reader.open(params); !error.ok()) {
        return failed(error);
    }
    if (Disk::Error error = reader.dataRanges(ranges); !error.ok()) {
        return failed(error);
    }

    const Nbd::ExportProperties& properties = reader.properties();
    const DiskGeometry& geometry = reader.geometry();
    std::cout << "context " << (properties.context.empty() ? "-" : properties.context) << "\n"
              << "geometry " << geometry.sectors << " " << geometry.sectorSize << " " << geometry.phySectorSize << "\n";
    for (const ByteRange& range : ranges) {
        std::cout << "range " << range.offset << " " << range.length << "\n";
    }

    FileDiskWriter writer;
    if (Disk::Error error = writer.open(argv[4]); !error.ok()) {
        return failed(error);
    }
    if (Disk::Error error = writer.setImageSize(properties.size); !error.ok()) {
        return failed(error);
    }

    std::vector<uint8_t> buffer(kChunk);
    for (const ByteRange& range : ranges) {
        for (uint64_t done = 0; done < range.length;) {
            const uint32_t count = static_cast<uint32_t>(std::min<uint64_t>(range.length - done, kChunk));
            if (Disk::Error error = reader.read(range.offset + done, count, buffer.data()); !error.ok()) {
                return failed(error);
            }
            if (Disk::Error error = writer.write(range.offset + done, count, buffer.data()); !error.ok()) {
                return failed(error);
            }
            done += count;
        }
    }
    if (Disk::Error error = writer.finish(); !error.ok()) {
        return failed(error);
    }

    std::cout << "discarded " << reader.discardedBytes() << "\n";
    return 0;
}
