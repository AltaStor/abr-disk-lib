// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)
//
// VMware VDDK disk source/target
//
#include "vddk_disk.h"

#include <algorithm>
#include <fstream>

#include "disk_detail.h"
#include "vddk_api.h"
#ifdef ABR_DISK_HAVE_SOAP
#include "vddk_vadp.h"
#endif

namespace {

constexpr uint32_t kVersionMajor = 6;
constexpr uint32_t kVersionMinor = 8;

// The VDDK entry points, bound by Vddk::loadLibrary. Nothing in this file may
// call through them before Session::connect has done that.
const Vddk::Api& vddk()
{
    return Vddk::api();
}

using Disk::ErrorCode;

// Every VDDK call below follows the same "check, tell, bail" shape; folding
// it here keeps the callers readable and makes the message the only variable.
Disk::Error vixCheck(const std::string& what, VixError vixError)
{
    if (!VIX_FAILED(vixError)) {
        return {};
    }
    char* msg = vddk().getErrorText(vixError, nullptr);
    Disk::Error error(ErrorCode::IoError, what + ": " + (msg ? msg : "unknown VDDK error"), vixError);
    vddk().freeErrorText(msg);
    return error;
}

// VixDiskLibConnectParams stores borrowed char* pointers; an empty option must
// stay NULL rather than point at an empty string.
char* optionalStr(const std::string& value)
{
    return value.empty() ? nullptr : const_cast<char*>(value.c_str());
}

// The lists VDDK hands back have to be released with their own free function,
// and the query loop has failure paths in the middle. Owning them makes those
// paths leak-free without a goto or a second free at every exit.
struct BlockListDeleter {
    void operator()(VixDiskLibBlockList* list) const { vddk().freeBlockList(list); }
};
using BlockListPtr = std::unique_ptr<VixDiskLibBlockList, BlockListDeleter>;

// Out of range chunk sizes make the allocated-block query fail with an
// opaque error, and zero would divide by zero below, so reject them up front.
Disk::Error checkQueryChunk(uint64_t sectors)
{
    if (sectors < VIXDISKLIB_MIN_CHUNK_SIZE || sectors > VIXDISKLIB_MAX_CHUNK_SIZE) {
        return Disk::Error(ErrorCode::InvalidArgument,
                           "query chunk of " + std::to_string(sectors) + " sectors is outside the range VDDK accepts ["
                               + std::to_string(VIXDISKLIB_MIN_CHUNK_SIZE) + ", "
                               + std::to_string(VIXDISKLIB_MAX_CHUNK_SIZE) + "]");
    }
    return {};
}

class VddkDisk : public IDiskReader, public IDiskWriter
{
public:
    // `connect` is the session's own, which outlives the disk as the connection the disk is opened on does.
    VddkDisk(const Vddk::ConnectParams& connect, const std::string& changeId, uint64_t queryChunkSize,
             bool blank = false)
        : m_connect(connect)
        , m_changeId(changeId)
        , m_queryChunkSize(queryChunkSize)
        , m_blank(blank)
    {}

    ~VddkDisk() override
    {
        if (m_info) {
            vddk().freeInfo(m_info);
        }
        if (m_handle) {
            vddk().close(m_handle);
        }
    }

    Disk::Error open(VixDiskLibConnection connection, const std::string& diskPath, bool readOnly)
    {
        m_diskPath = diskPath;
        const uint32 flags = readOnly ? VIXDISKLIB_FLAG_OPEN_READ_ONLY : 0u;

        if (Disk::Error error = vixCheck("failed to open disk '" + diskPath + "'",
                                         vddk().open(connection, diskPath.c_str(), flags, &m_handle));
            !error.ok()) {
            m_handle = nullptr;
            return error;
        }

        if (Disk::Error error = vixCheck("failed to query info of disk '" + diskPath + "'",
                                         vddk().getInfo(m_handle, &m_info));
            !error.ok()) {
            m_info = nullptr;
            return error;
        }

        m_geometry.sectorSize = m_info->logicalSectorSize;
        m_geometry.phySectorSize = m_info->physicalSectorSize;
        m_geometry.sectors = m_info->capacity;

        // Everything below converts between bytes and sectors by dividing, so a
        // disk that reports no sector size has to be rejected here.
        if (m_geometry.sectorSize == 0) {
            return Disk::Error(ErrorCode::InvalidFormat,
                               "disk '" + diskPath + "' reports a zero logical sector size");
        }

        Disk::Detail::info("Disk '" + diskPath + "' opened using transport mode '"
                           + vddk().getTransportMode(m_handle) + "'");
        return {};
    }

    void setStopToken(std::stop_token token) override { m_stop = std::move(token); }

    const DiskGeometry& geometry() const override { return m_geometry; }

    Disk::Error dataRanges(std::vector<ByteRange>& ranges) override
    {
        ranges.clear();
        if (m_changeId.empty()) {
            return queryAllocatedBlocks(ranges);
        }
        return queryChangedAreas(ranges);
    }

    Disk::Error read(uint64_t offset, uint32_t length, void* pBuf) override
    {
        if (Disk::Error error = checkAlignment("read", offset, length); !error.ok()) {
            return error;
        }
        return vixCheck("failed to read disk data",
                        vddk().read(m_handle, offset / m_geometry.sectorSize,
                                    length / m_geometry.sectorSize, static_cast<uint8*>(pBuf)));
    }

    Disk::Error write(uint64_t offset, uint32_t length, const void* pBuf) override
    {
        if (Disk::Error error = checkAlignment("write", offset, length); !error.ok()) {
            return error;
        }
        m_blank.wrote(offset, length);
        return vixCheck("failed to write disk data",
                        vddk().write(m_handle, offset / m_geometry.sectorSize,
                                     length / m_geometry.sectorSize,
                                     static_cast<const uint8*>(pBuf)));
    }

    Disk::Error writeZeros(uint64_t offset, uint64_t length) override
    {
        return Disk::Detail::writeZeroBuffers(*this, offset, m_blank.toWrite(offset, length), m_stop);
    }

    // The disk already has the geometry it was created with; a restore cannot
    // change it, and whether the two agree is the caller's to check.
    Disk::Error setImageSize(uint64_t) override { return {}; }

    Disk::Error finish() override { return {}; }

private:
    Disk::Error checkAlignment(const char* op, uint64_t offset, uint32_t length) const
    {
        if (offset % m_geometry.sectorSize != 0 || length % m_geometry.sectorSize != 0) {
            return Disk::Error(ErrorCode::InvalidArgument,
                               "unaligned disk " + std::string(op) + " of " + std::to_string(length)
                                   + " bytes at offset " + std::to_string(offset) + " (sector size "
                                   + std::to_string(m_geometry.sectorSize) + ")");
        }
        return {};
    }

    void appendRange(std::vector<ByteRange>& ranges, const VixDiskLibBlock& block) const
    {
        ranges.push_back({block.offset * m_geometry.sectorSize,
                          block.length * m_geometry.sectorSize});
    }

    void appendBlocks(std::vector<ByteRange>& ranges, const VixDiskLibBlockList& list) const
    {
        for (uint32 i = 0; i < list.numBlocks; i++) {
            appendRange(ranges, list.blocks[i]);
        }
    }

    Disk::Error queryAllocatedBlocks(std::vector<ByteRange>& ranges)
    {
        if (Disk::Error error = checkQueryChunk(m_queryChunkSize); !error.ok()) {
            return error;
        }

        const uint64_t capacity = m_geometry.sectors;
        // VDDK reports whole chunks only, so the walk covers the disk up to the
        // last chunk boundary and the remainder is handled after the loop.
        const uint64_t queryable = capacity - capacity % m_queryChunkSize;
        const uint64_t maxPerQuery = m_queryChunkSize * VIXDISKLIB_MAX_CHUNK_NUMBER;
        uint64_t offset = 0;

        while (offset < queryable) {
            if (m_stop.stop_requested()) {
                return Disk::Detail::cancelled();
            }
            const uint64_t sectors = std::min(queryable - offset, maxPerQuery);

            VixDiskLibBlockList* rawList = nullptr;
            VixError vixError = vddk().queryAllocatedBlocks(
                m_handle, offset, sectors, m_queryChunkSize, &rawList);
            BlockListPtr blockList(rawList);
            if (Disk::Error error = vixCheck("failed to query allocated blocks", vixError); !error.ok()) {
                return error;
            }

            if (blockList) {
                appendBlocks(ranges, *blockList);
            }
            offset += sectors;
        }

        // The tail below one chunk cannot be queried, so back it up unconditionally.
        if (offset < capacity) {
            appendRange(ranges, VixDiskLibBlock{offset, capacity - offset});
        }
        return {};
    }

    // What changed on the disk is vSphere's to say, through the VM's QueryChangedDiskAreas.
    // Only the question goes there: the data itself is still read through the VDDK.
    Disk::Error queryChangedAreas(std::vector<ByteRange>& ranges)
    {
#ifdef ABR_DISK_HAVE_SOAP
        return Vddk::Vadp::queryChangedAreas(m_connect, m_diskPath, m_changeId, m_geometry.sectorSize,
                                             m_geometry.sectors * m_geometry.sectorSize, m_stop, ranges);
#else
        (void)ranges;
        return Disk::Error(ErrorCode::NotSupported,
                           "the changed areas of '" + m_diskPath + "' are queried through the vSphere SOAP API, "
                           "and this build does not have it");
#endif
    }

    const Vddk::ConnectParams& m_connect;
    VixDiskLibHandle m_handle = nullptr;
    VixDiskLibInfo* m_info = nullptr;
    DiskGeometry m_geometry;
    std::string m_diskPath;
    std::string m_changeId;
    uint64_t m_queryChunkSize;
    std::stop_token m_stop;
    Disk::Detail::BlankTail m_blank;
};

// Points the VDDK struct at the strings the session owns. Only the VMX spec is
// supported: a disk is addressed by its VM, not by datastore or FCD.
void fillConnectParams(VixDiskLibConnectParams& out, const Vddk::ConnectParams& params)
{
    out.serverName = optionalStr(params.host);
    out.credType = VIXDISKLIB_CRED_UID;
    out.creds.uid.userName = optionalStr(params.user);
    out.creds.uid.password = optionalStr(params.password);
    out.thumbPrint = optionalStr(params.thumbPrint);
    out.port = params.port;
    out.nfcHostPort = params.nfcHostPort;
    out.specType = VIXDISKLIB_SPEC_VMX;
    out.vmxSpec = optionalStr(params.vmxSpec);
}

} // namespace

Vddk::Session::~Session()
{
    auto* connectParams = static_cast<VixDiskLibConnectParams*>(m_connectParams);

    if (m_connection) {
        vddk().disconnect(static_cast<VixDiskLibConnection>(m_connection));
    }
    if (m_accessPrepared) {
        vddk().endAccess(connectParams, m_params.identity.c_str());
    }
    if (connectParams) {
        vddk().freeConnectParams(connectParams);
    }
    if (m_initialized) {
        vddk().exit();
    }
}

Disk::Error Vddk::Session::connect(const ConnectParams& params, bool readOnly)
{
    if (m_initialized) {
        return Disk::Error(ErrorCode::InvalidArgument, "VDDK session is already connected");
    }
    // A remote disk is addressed as "this VMDK of that VM", so the host alone is
    // not enough to locate it.
    if (!params.host.empty() && params.vmxSpec.empty()) {
        return Disk::Error(ErrorCode::InvalidArgument,
                           "a VM spec is required to open a disk on host '" + params.host + "'");
    }

    m_params = params;

    // Nothing above this line may touch the VDDK: the entry points are bound
    // here, from whatever installation the library search path leads to.
    if (Disk::Error error = loadLibrary(m_params.libraryDir, m_params.libraryFile); !error.ok()) {
        return error;
    }

    // A configuration file the library cannot read is not an error to the VDDK: it starts with its defaults.
    // What the file was meant to switch on then fails much later and for no stated reason, as a restore whose
    // disk will not open for writing, so the file is checked here where its name can still be reported.
    if (!m_params.configFile.empty() && !std::ifstream(m_params.configFile)) {
        return Disk::Error(ErrorCode::InvalidArgument,
                           "cannot read the VDDK configuration file '" + m_params.configFile + "'");
    }

    // InitEx is told where that installation turned out to be so that it looks
    // for the transport plugins in the same bundle the library came from.
    // Every VDDK since 1.1 has InitEx, and with no configuration file it is what Init was.
    if (Disk::Error error = vixCheck("failed to initialize VDDK",
                                     vddk().initEx(kVersionMajor, kVersionMinor, nullptr, nullptr, nullptr,
                                                   optionalStr(installRoot()), optionalStr(m_params.configFile)));
        !error.ok()) {
        return error;
    }
    m_initialized = true;

    VixDiskLibConnectParams* connectParams = vddk().allocateConnectParams();
    if (!connectParams) {
        return Disk::Error(ErrorCode::IoError, "failed to allocate VDDK connection parameters");
    }
    m_connectParams = connectParams;

    // Without a host the VMDK is opened straight off the local filesystem, which
    // needs neither credentials nor the VM to be put into backup mode.
    if (!m_params.host.empty()) {
        fillConnectParams(*connectParams, m_params);

        VixError vixError = vddk().prepareForAccess(connectParams, m_params.identity.c_str());

        // VIX_E_OPERATION_DISABLED here means the VM still carries a disable put
        // in place under our own identity, which can only be a leftover: a run
        // that died between PrepareForAccess and EndAccess never got to release it.
        // Releasing it is exactly what EndAccess is for, so clear it and try
        // once more instead of leaving the VM unbackupable until someone runs
        // another tool by hand.
        if (VIX_ERROR_CODE(vixError) == VIX_E_OPERATION_DISABLED) {
            Disk::Detail::warn("clearing an access lock left behind by an earlier run");
            vddk().endAccess(connectParams, m_params.identity.c_str());
            vixError = vddk().prepareForAccess(connectParams, m_params.identity.c_str());
        }

        // A standalone ESXi host has no vCenter to hold the relocation lock
        // PrepareForAccess takes, and answers VIX_E_NOT_SUPPORTED_ON_REMOTE_OBJECT.
        // Nothing can move the VM there behind our back anyway, so there is
        // nothing to prepare and, with m_accessPrepared left false, nothing for
        // EndAccess to release either.
        if (VIX_ERROR_CODE(vixError) != VIX_E_NOT_SUPPORTED_ON_REMOTE_OBJECT) {
            if (Disk::Error error = vixCheck("failed to prepare the virtual machine for access", vixError);
                !error.ok()) {
                return error;
            }
            m_accessPrepared = true;
        }
    }

    VixDiskLibConnection connection = nullptr;
    if (Disk::Error error = vixCheck("failed to connect",
                                     vddk().connectEx(connectParams, readOnly, optionalStr(m_params.snapshotRef),
                                                      optionalStr(m_params.transportModes), &connection));
        !error.ok()) {
        return error;
    }
    m_connection = connection;

    return {};
}

Vddk::DiskReader::DiskReader() = default;
Vddk::DiskReader::~DiskReader() = default;

Disk::Error Vddk::DiskReader::open(Session& session, const std::string& diskPath,
                                   const std::string& changeId, uint64_t queryChunkSize)
{
    m_impl.reset();

    if (!session.m_connection) {
        return Disk::Error(ErrorCode::InvalidArgument, "the VDDK session is not connected");
    }
    if (m_stop.stop_requested()) {
        return Disk::Detail::cancelled();
    }

    auto disk = std::make_unique<VddkDisk>(session.m_params, changeId, queryChunkSize);
    disk->setStopToken(m_stop);
    if (Disk::Error error = disk->open(static_cast<VixDiskLibConnection>(session.m_connection), diskPath, true);
        !error.ok()) {
        return error;
    }
    m_impl = std::move(disk);
    return {};
}

ABR_DISK_FORWARD_READER(Vddk::DiskReader)

Vddk::DiskWriter::DiskWriter() = default;
Vddk::DiskWriter::~DiskWriter() = default;

Disk::Error Vddk::DiskWriter::open(Session& session, const std::string& diskPath, bool blank)
{
    m_impl.reset();

    if (!session.m_connection) {
        return Disk::Error(ErrorCode::InvalidArgument, "the VDDK session is not connected");
    }
    if (m_stop.stop_requested()) {
        return Disk::Detail::cancelled();
    }

    auto disk = std::make_unique<VddkDisk>(session.m_params, "", 0, blank);
    disk->setStopToken(m_stop);
    if (Disk::Error error = disk->open(static_cast<VixDiskLibConnection>(session.m_connection), diskPath, false);
        !error.ok()) {
        return error;
    }
    m_impl = std::move(disk);
    return {};
}

ABR_DISK_FORWARD_WRITER(Vddk::DiskWriter)

std::unique_ptr<IDiskReader> Vddk::Session::openReader(const std::string& diskPath,
                                                       const std::string& changeId,
                                                       uint64_t queryChunkSize, Disk::Error& error)
{
    auto reader = std::make_unique<DiskReader>();
    error = reader->open(*this, diskPath, changeId, queryChunkSize);
    if (!error.ok()) {
        return nullptr;
    }
    return reader;
}

std::unique_ptr<IDiskWriter> Vddk::Session::openWriter(const std::string& diskPath, Disk::Error& error)
{
    auto writer = std::make_unique<DiskWriter>();
    error = writer->open(*this, diskPath);
    if (!error.ok()) {
        return nullptr;
    }
    return writer;
}
