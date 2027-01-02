// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)
//
// Self-test of what can be tested without a hypervisor: the file backend,
// through the exported classes, and what an unopened disk answers with.
//
// The virtual disk backends need the real thing behind them -- an elevated
// process on a Hyper-V host, a VDDK and something for it to open -- and are
// tested from the tools, end to end. This only reports which of them the build
// carries.
// The NBD backend is the exception: nbd-selftest.sh reads a qemu-storage-daemon export with it.
//
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stop_token>
#include <string>
#include <vector>

#include "disk_device.h"
#include "nbd_disk.h"
#include "vddk_disk.h"
#include "soap_disk.h"
#include "vhdx_disk.h"

namespace {

using Disk::ErrorCode;

int g_failures = 0;

void check(bool condition, const char* what, int line)
{
    if (!condition) {
        std::cout << "FAILED (line " << line << "): " << what << "\n";
        ++g_failures;
    }
}

#define CHECK(condition) check((condition), #condition, __LINE__)

std::vector<uint8_t> pattern(size_t size, uint8_t seed)
{
    std::vector<uint8_t> data(size);
    for (size_t i = 0; i < size; ++i) {
        data[i] = static_cast<uint8_t>(seed + i * 31);
    }
    return data;
}

void testUnopened()
{
    FileDiskReader reader;
    FileDiskWriter writer;
    std::vector<ByteRange> ranges;
    uint8_t byte = 0;

    CHECK(reader.geometry().sectors == 0);
    CHECK(!reader.dataRanges(ranges).ok());
    CHECK(!reader.read(0, 1, &byte).ok());
    CHECK(writer.geometry().sectors == 0);
    CHECK(!writer.write(0, 1, &byte).ok());
    CHECK(!writer.writeZeros(0, 1).ok());
    CHECK(!writer.finish().ok());
    CHECK(reader.read(0, 1, &byte).code() == ErrorCode::InvalidArgument);
}

void testMissing(const std::string& directory)
{
    FileDiskReader reader;
    CHECK(!reader.open(directory + "/no-such-file.img").ok());

    Disk::Error error;
    CHECK(openFileReader(directory + "/no-such-file.img", error) == nullptr);
    CHECK(error.code() == ErrorCode::IoError);
    CHECK(error.message().find("no-such-file.img") != std::string::npos);
    CHECK(error.message().find('\n') == std::string::npos);
    CHECK(error.systemCode().has_value());

    // An incremental is applied onto a restored full, so there has to be one.
    FileDiskWriter writer;
    CHECK(!writer.open(directory + "/no-such-file.img", true).ok());
}

void testRoundTrip(const std::string& directory)
{
    const std::string path = directory + "/disk.img";
    const uint64_t imageSize = 1024 * 1024;
    const std::vector<uint8_t> head = pattern(4096, 1);
    const std::vector<uint8_t> middle = pattern(8192, 77);

    {
        FileDiskWriter writer;
        CHECK(writer.open(path).ok());

        // No fixed layout of its own, so nothing for a backup to be held against.
        CHECK(writer.geometry().sectors == 0);
        CHECK(writer.setImageSize(imageSize).ok());
        CHECK(writer.write(0, static_cast<uint32_t>(head.size()), head.data()).ok());
        CHECK(writer.write(65536, static_cast<uint32_t>(middle.size()), middle.data()).ok());
        CHECK(writer.finish().ok());
    }

    // Sized to the image, not to the last range written.
    CHECK(std::filesystem::file_size(std::filesystem::path(path)) == imageSize);

    {
        FileDiskReader reader;
        CHECK(reader.open(path).ok());
        CHECK(reader.geometry().sectorSize == 512);
        CHECK(reader.geometry().phySectorSize == 512);
        CHECK(reader.geometry().sectors == imageSize / 512);

        std::vector<ByteRange> ranges;
        CHECK(reader.dataRanges(ranges).ok());
        CHECK(ranges.size() == 1 && ranges[0].offset == 0 && ranges[0].length == imageSize);

        std::vector<uint8_t> buffer(middle.size());
        CHECK(reader.read(0, static_cast<uint32_t>(head.size()), buffer.data()).ok());
        CHECK(std::memcmp(buffer.data(), head.data(), head.size()) == 0);
        CHECK(reader.read(65536, static_cast<uint32_t>(middle.size()), buffer.data()).ok());
        CHECK(buffer == middle);

        // The gap between the two ranges, and the tail, read back as zeros.
        CHECK(reader.read(32768, 4096, buffer.data()).ok());
        CHECK(std::all_of(buffer.begin(), buffer.begin() + 4096, [](uint8_t b) { return b == 0; }));
        CHECK(reader.read(imageSize - 4096, 4096, buffer.data()).ok());
        CHECK(std::all_of(buffer.begin(), buffer.begin() + 4096, [](uint8_t b) { return b == 0; }));

        // Past the end is a failure, not a short read.
        CHECK(!reader.read(imageSize, 512, buffer.data()).ok());
    }

    // An incremental onto the same target: what it does not write stays.
    const std::vector<uint8_t> patch = pattern(4096, 200);
    {
        Disk::Error error;
        auto writer = openFileWriter(path, true, error);
        CHECK(error.ok());
        CHECK(writer != nullptr);
        if (writer) {
            CHECK(writer->setImageSize(imageSize).ok());
            CHECK(writer->write(65536, static_cast<uint32_t>(patch.size()), patch.data()).ok());
            CHECK(writer->finish().ok());
        }
    }
    {
        Disk::Error error;
        auto reader = openFileReader(path, error);
        CHECK(error.ok());
        CHECK(reader != nullptr);
        if (reader) {
            std::vector<uint8_t> buffer(head.size());
            CHECK(reader->read(0, static_cast<uint32_t>(head.size()), buffer.data()).ok());
            CHECK(buffer == head);
            CHECK(reader->read(65536, static_cast<uint32_t>(patch.size()), buffer.data()).ok());
            CHECK(buffer == patch);
            CHECK(reader->read(65536 + 4096, 4096, buffer.data()).ok());
            CHECK(std::memcmp(buffer.data(), middle.data() + 4096, 4096) == 0);
        }
    }

    // A full restore onto the same target: what was there before goes.
    {
        FileDiskWriter writer;
        CHECK(writer.open(path, false).ok());
        CHECK(writer.setImageSize(8192).ok());
        CHECK(writer.write(4096, 4096, head.data()).ok());
        CHECK(writer.finish().ok());
    }
    {
        FileDiskReader reader;
        CHECK(reader.open(path).ok());
        CHECK(reader.geometry().sectors == 16);

        std::vector<uint8_t> buffer(4096);
        CHECK(reader.read(0, 4096, buffer.data()).ok());
        CHECK(std::all_of(buffer.begin(), buffer.end(), [](uint8_t b) { return b == 0; }));
    }

    // A regular file has no sector size for the host to report.
    uint32_t logical = 7;
    uint32_t physical = 9;
    CHECK(!Disk::deviceSectorSize(path, logical, physical));
    CHECK(logical == 7 && physical == 9);
}

bool isZero(const std::string& path, uint64_t offset, uint32_t length)
{
    FileDiskReader reader;
    std::vector<uint8_t> buffer(length, 0xff);
    return reader.open(path).ok() && reader.read(offset, length, buffer.data()).ok()
        && std::all_of(buffer.begin(), buffer.end(), [](uint8_t b) { return b == 0; });
}

bool holds(const std::string& path, uint64_t offset, const std::vector<uint8_t>& data)
{
    FileDiskReader reader;
    std::vector<uint8_t> buffer(data.size());
    return reader.open(path).ok()
        && reader.read(offset, static_cast<uint32_t>(data.size()), buffer.data()).ok() && buffer == data;
}

void testZeros(const std::string& directory)
{
    const std::string path = directory + "/zeros.img";
    const uint64_t size = 1024 * 1024;
    const std::vector<uint8_t> block = pattern(65536, 5);

    // A new file: zeros before, between and after the data, and no image size to say where it ends.
    {
        FileDiskWriter writer;
        CHECK(writer.open(path).ok());
        CHECK(writer.writeZeros(0, 65536).ok());
        CHECK(writer.write(65536, 65536, block.data()).ok());
        CHECK(writer.writeZeros(131072, size - 131072).ok());
        CHECK(writer.finish().ok());
    }
    CHECK(std::filesystem::file_size(std::filesystem::path(path)) == size);
    CHECK(isZero(path, 0, 65536));
    CHECK(holds(path, 65536, block));
    CHECK(isZero(path, 131072, static_cast<uint32_t>(size - 131072)));

    // A file full of data: only the range asked for is zeroed, to the byte, and the file keeps its size.
    const std::vector<uint8_t> full = pattern(size, 9);
    {
        FileDiskWriter writer;
        CHECK(writer.open(path).ok());
        CHECK(writer.write(0, static_cast<uint32_t>(size), full.data()).ok());
        CHECK(writer.finish().ok());
    }
    {
        FileDiskWriter writer;
        CHECK(writer.open(path, true).ok());
        CHECK(writer.writeZeros(1000, 300000).ok());
        CHECK(writer.writeZeros(size - 512, 512).ok());
        CHECK(writer.writeZeros(4096, 0).ok());
        CHECK(writer.finish().ok());
    }
    CHECK(std::filesystem::file_size(std::filesystem::path(path)) == size);
    CHECK(holds(path, 0, {full.begin(), full.begin() + 1000}));
    CHECK(isZero(path, 1000, 300000));
    CHECK(holds(path, 301000, {full.begin() + 301000, full.end() - 512}));
    CHECK(isZero(path, size - 512, 512));

    // Zeros that begin inside the file and end past it.
    {
        FileDiskWriter writer;
        CHECK(writer.open(path, true).ok());
        CHECK(writer.writeZeros(size - 4096, 8192).ok());
        CHECK(writer.finish().ok());
    }
    CHECK(std::filesystem::file_size(std::filesystem::path(path)) == size + 4096);
    CHECK(isZero(path, size - 4096, 8192));
}

void testStop(const std::string& directory)
{
    const std::string path = directory + "/stop.img";
    const std::vector<uint8_t> block = pattern(4096, 3);
    std::vector<uint8_t> buffer(block.size());
    std::vector<ByteRange> ranges;

    // A stop while the disks are open ends the next call, whichever it is.
    {
        std::stop_source stop;
        FileDiskWriter writer;
        writer.setStopToken(stop.get_token());
        CHECK(writer.open(path).ok());
        CHECK(writer.write(0, 4096, block.data()).ok());

        FileDiskReader reader;
        reader.setStopToken(stop.get_token());
        CHECK(reader.open(path).ok());
        CHECK(reader.read(0, 4096, buffer.data()).ok());

        stop.request_stop();
        CHECK(reader.dataRanges(ranges).code() == ErrorCode::Cancelled);
        CHECK(reader.read(0, 4096, buffer.data()).code() == ErrorCode::Cancelled);
        CHECK(writer.write(0, 4096, block.data()).code() == ErrorCode::Cancelled);
        CHECK(writer.writeZeros(0, 4096).code() == ErrorCode::Cancelled);
        CHECK(writer.finish().code() == ErrorCode::Cancelled);
    }

    // One before that keeps the target as it was.
    std::stop_source stop;
    stop.request_stop();
    FileDiskReader reader;
    FileDiskWriter writer;
    reader.setStopToken(stop.get_token());
    writer.setStopToken(stop.get_token());
    CHECK(reader.open(path).code() == ErrorCode::Cancelled);
    CHECK(writer.open(path).code() == ErrorCode::Cancelled);
    CHECK(holds(path, 0, block));
}

void testError()
{
    const Disk::Error none;
    CHECK(none.ok());
    CHECK(none.code() == ErrorCode::NoError);
    CHECK(!none.systemCode());

    const Disk::Error error = Disk::Error(ErrorCode::NotSupported, "no such disk", 5).withHint("Try another.");
    CHECK(!error.ok());
    CHECK(error.code() == ErrorCode::NotSupported);
    CHECK(error.message() == "no such disk");
    CHECK(error.hint() == "Try another.");
    CHECK(error.systemCode() == uint64_t{5});
}

void testBackends()
{
#ifdef ABR_DISK_HAVE_VHDX
    CHECK(Disk::hasVhdx());
    CHECK(Vhdx::isRemotePath("\\\\server\\share\\disk.vhdx"));
    CHECK(Vhdx::isRemotePath("\\\\?\\UNC\\server\\share\\disk.vhdx"));
    CHECK(Vhdx::isRemotePath("//server/share/disk.vhdx"));
    CHECK(!Vhdx::isRemotePath("C:\\VMs\\disk.vhdx"));
    CHECK(!Vhdx::isRemotePath("\\\\.\\PhysicalDrive1"));
    CHECK(!Vhdx::isRemotePath("\\\\?\\C:\\VMs\\disk.vhdx"));
    CHECK(!Vhdx::isRemotePath("\\\\server"));
#else
    CHECK(!Disk::hasVhdx());
#endif

#ifdef ABR_DISK_HAVE_VDDK
    CHECK(Disk::hasVddk());

    // No session, no disk -- and no VDDK is touched finding that out.
    Vddk::Session session;
    Vddk::DiskReader reader;
    CHECK(!reader.open(session, "[datastore] vm/vm.vmdk").ok());
#else
    CHECK(!Disk::hasVddk());
#endif

#ifdef ABR_DISK_HAVE_SOAP
    CHECK(Disk::hasSoap());

    // Unopened, and refused before any connection is made: no host is reached from here.
    Soap::DiskReader soapReader;
    Soap::DiskWriter soapWriter;
    std::vector<ByteRange> ranges;
    uint8_t byte = 0;
    CHECK(soapReader.geometry().sectors == 0);
    CHECK(!soapReader.dataRanges(ranges).ok());
    CHECK(!soapReader.read(0, 1, &byte).ok());
    CHECK(soapReader.nextChangeId().empty());
    CHECK(!soapWriter.write(0, 1, &byte).ok());
    CHECK(!soapWriter.finish().ok());
    CHECK(!soapWriter.creates());
    CHECK(soapWriter.writeZeros(0, 1).code() == ErrorCode::InvalidArgument);

    Soap::ConnectParams params;
    params.host = "vcenter.invalid";
    params.user = "backup";
    params.vm = "vm-1";
    CHECK(!soapReader.open(params, "dir/disk.vmdk").ok());      // no datastore
    CHECK(!soapReader.open(params, "[ds] ").ok());              // no file
    CHECK(!soapWriter.open(params, "dir/disk.vmdk", 4096).ok()); // neither a name nor a path

    params.vm.clear();
    CHECK(!soapReader.open(params, "[ds] dir/disk.vmdk").ok());  // reading needs the VM
    CHECK(!soapWriter.open(params, "disk.vmdk", 4096).ok());     // a disk without a VM needs a path
#else
    CHECK(!Disk::hasSoap());
#endif

#ifdef ABR_DISK_HAVE_NBD
    CHECK(Disk::hasNbd());

    // Unopened, and refused before any server is reached. A live export is tested by nbd-selftest.sh.
    Nbd::DiskReader nbdReader;
    std::vector<ByteRange> nbdRanges;
    uint8_t nbdByte = 0;
    CHECK(nbdReader.geometry().sectors == 0);
    CHECK(!nbdReader.dataRanges(nbdRanges).ok());
    CHECK(!nbdReader.read(0, 1, &nbdByte).ok());
    CHECK(nbdReader.properties().size == 0);
    CHECK(nbdReader.discardedBytes() == 0);

    Nbd::ReaderParams nbdParams;
    CHECK(!nbdReader.open(nbdParams).ok());                                      // no server
    nbdParams.server = "nbd+unix:///disk?socket=/nonexistent/abr.sock";
    nbdParams.exportName = "disk";
    CHECK(!nbdReader.open(nbdParams).ok());                                      // a URI names its own export
    nbdParams.server = "/nonexistent/abr.sock";
    Disk::Error nbdError;
    CHECK(Nbd::openReader(nbdParams, nbdError) == nullptr);                 // nothing listens there
    CHECK(nbdError.code() == ErrorCode::IoError);
#else
    CHECK(!Disk::hasNbd());
#endif
}

} // namespace

int main(int argc, char* argv[])
{
    if (argc != 2) {
        std::cerr << "Usage: abr-disk-selftest SCRATCH_DIR\n";
        return 2;
    }

    const std::string directory = argv[1];
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(directory), ec);

    std::cout << "Backends: file/device" << (Disk::hasVhdx() ? ", Hyper-V VHD/VHDX" : "")
              << (Disk::hasVddk() ? ", VMware VDDK" : "") << (Disk::hasSoap() ? ", VMware SOAP" : "")
              << (Disk::hasNbd() ? ", NBD" : "") << "\n";

    // Nothing of the library may end up on the terminal, whatever fails: an error is its caller's to show.
    std::ostringstream terminal;
    std::streambuf* const pError = std::cerr.rdbuf(terminal.rdbuf());

    testError();
    testUnopened();
    testMissing(directory);
    testRoundTrip(directory);
    testZeros(directory);
    testStop(directory);
    testBackends();

    std::cerr.rdbuf(pError);
    CHECK(terminal.str().empty());

    std::filesystem::remove_all(std::filesystem::path(directory), ec);

    if (g_failures != 0) {
        std::cout << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "All checks passed\n";
    return 0;
}
