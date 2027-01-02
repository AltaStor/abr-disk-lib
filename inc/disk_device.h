// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)
//
// Byte-oriented disk source/target abstraction
//
#pragma once

#include <cstdint>
#include <memory>
#include <stop_token>
#include <string>
#include <vector>

#include "disk_error.h"

struct DiskGeometry {
    uint64_t sectors = 0;
    uint32_t sectorSize = 0;
    uint32_t phySectorSize = 0;
};

struct ByteRange {
    uint64_t offset;
    uint64_t length;
};

//
// Read side of a backup source. Offsets and lengths are byte counts so the
// backup loop is identical for a plain file, a disk device and a virtual disk
// behind a hypervisor's own disk API -- Hyper-V's virtual disk service
// (vhdx_disk.h), VMware's VDDK (vddk_disk.h).
//
class IDiskReader
{
public:
    virtual ~IDiskReader() = default;

    // Lets another thread end the work: once the token is stopped, every call fails with ErrorCode::Cancelled.
    // Given before open(), it ends the open too.
    // A wait for a vSphere or an NBD server ends within a fraction of a second. A transfer that the system or the VDDK
    // is carrying out is waited for, so one of a few megabytes is what a stop can take.
    virtual void setStopToken(std::stop_token token) = 0;

    virtual const DiskGeometry& geometry() const = 0;

    // Regions worth reading: for an incremental of a virtual disk, the blocks
    // the hypervisor reports changed since a change tracking id; the allocated
    // blocks where it can say which those are; the whole extent otherwise.
    virtual Disk::Error dataRanges(std::vector<ByteRange>& ranges) = 0;

    virtual Disk::Error read(uint64_t offset, uint32_t length, void* pBuf) = 0;
};

//
// Write side of a restore target.
//
class IDiskWriter
{
public:
    virtual ~IDiskWriter() = default;

    // As for a reader. A stopped target is not finished: finish() fails as well, and the destructor removes
    // what the target created, where the class says that it does.
    virtual void setStopToken(std::stop_token token) = 0;

    // A zeroed geometry means the target has no fixed layout (a plain file),
    // so no compatibility check against the backup applies.
    virtual const DiskGeometry& geometry() const = 0;

    // A restore writes only the ranges the backup holds, so a target that
    // starts out empty would otherwise end at the last of them -- short of the
    // original disk, losing whatever sits in the unwritten tail. Declaring the
    // image size lets a file target match the disk it came from; a target with
    // a fixed layout of its own has nothing to do here.
    virtual Disk::Error setImageSize(uint64_t byteSize) = 0;

    virtual Disk::Error write(uint64_t offset, uint32_t length, const void* pBuf) = 0;

    // Makes the range read as zeros, in the cheapest way the target has: nothing at all where it reads as zeros already,
    // a hole in a file, and zeros written where there is no other way.
    // The call is for ranges the source knows to be empty. Ranges that are neither written nor zeroed keep what
    // the target held before.
    virtual Disk::Error writeZeros(uint64_t offset, uint64_t length) = 0;

    virtual Disk::Error finish() = 0;
};

//
// A plain file, or a disk or volume named as a device -- /dev/sdb on Linux,
// \\.\PhysicalDrive2 or \\.\E: on Windows. Which of the two a path is gets
// worked out by asking what was opened, not by reading the name.
//
// "Local or remote" is the path's business here: a file on an NFS mount or a
// UNC path on an SMB share is opened exactly like one on a local disk, with
// whatever credentials the host already holds for it.
//
// Every class this library exports has the same shape: default constructed,
// then open(). Until open() succeeds the object answers with a zeroed
// geometry and fails every transfer. The backend itself stays behind a pointer,
// so that no public header has to pull in a host's or a hypervisor's own.
//
class FileDiskReader final : public IDiskReader
{
public:
    FileDiskReader();
    ~FileDiskReader() override;

    Disk::Error open(const std::string& path);

    void setStopToken(std::stop_token token) override;
    const DiskGeometry& geometry() const override;
    Disk::Error dataRanges(std::vector<ByteRange>& ranges) override;
    Disk::Error read(uint64_t offset, uint32_t length, void* pBuf) override;

private:
    std::stop_token m_stop;
    std::unique_ptr<IDiskReader> m_impl;
};

class FileDiskWriter final : public IDiskWriter
{
public:
    FileDiskWriter();
    ~FileDiskWriter() override;

    // keepExisting appends to whatever is already at path instead of emptying
    // it, which is what applying an incremental onto an already restored full
    // needs.
    Disk::Error open(const std::string& path, bool keepExisting = false);

    void setStopToken(std::stop_token token) override;
    const DiskGeometry& geometry() const override;
    Disk::Error setImageSize(uint64_t byteSize) override;
    Disk::Error write(uint64_t offset, uint32_t length, const void* pBuf) override;
    Disk::Error writeZeros(uint64_t offset, uint64_t length) override;
    Disk::Error finish() override;

private:
    std::stop_token m_stop;
    std::unique_ptr<IDiskWriter> m_impl;
};

// The two classes above, opened; null, with the reason in `error`, when the open failed.
std::unique_ptr<IDiskReader> openFileReader(const std::string& path, Disk::Error& error);
std::unique_ptr<IDiskWriter> openFileWriter(const std::string& path, bool keepExisting, Disk::Error& error);

namespace Disk
{
    // The virtual disk backends this build of the library carries. Which ones
    // it does is decided when the library is configured (ABR_DISK_WITH_VHDX,
    // ABR_DISK_WITH_VDDK, ABR_DISK_WITH_SOAP, ABR_DISK_WITH_NBD), and a caller
    // that includes a backend's header also sees it at compile time, as
    // ABR_DISK_HAVE_VHDX, ABR_DISK_HAVE_VDDK, ABR_DISK_HAVE_SOAP and
    // ABR_DISK_HAVE_NBD.
    bool hasVhdx();
    bool hasVddk();
    bool hasSoap();
    bool hasNbd();

    // The logical and physical sector size of the disk or volume at path, as
    // the host's storage stack reports them -- BLKSSZGET and BLKPBSZGET on
    // Linux, Win::sectorSizes on Windows. Both are left alone unless this
    // returns true.
    //
    // Which of a device and a plain file the path named is settled by asking
    // it, not by reading the name: the queries fail on a file, and false is
    // then the right answer -- a regular file has no geometry of its own. A
    // device the host declines to describe is the same false, silently: what
    // to assume instead, and whether to say so, is the caller's to decide.
    bool deviceSectorSize(const std::string& path, uint32_t& logical, uint32_t& physical);
}
