// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)
//
// Runtime binding of the Windows virtual disk API (virtdisk.dll)
//
#include "virtdisk_api.h"

#include "win_util.h"

namespace {

constexpr const wchar_t* kLibraryName = L"virtdisk.dll";

VirtDisk::Api g_api;
HMODULE g_module = nullptr;

// GetProcAddress hands back a FARPROC, which is no more the entry point's type
// than a void* is; the detour through void* is what keeps GCC from warning
// about the cast between function types. The destination type comes from the
// caller, so nothing is asserted here beyond what virtdisk.h already declares.
template <typename Fn>
Disk::Error bindEntryPoint(Fn& entryPoint, const char* symbol, VirtDisk::Need need)
{
    entryPoint = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(g_module, symbol)));
    if (!entryPoint && need == VirtDisk::Need::Required) {
        return Disk::Error(Disk::ErrorCode::NotSupported,
                           "virtdisk.dll does not export '" + std::string(symbol) + "'");
    }
    return {};
}

// Binding stops at the first missing required symbol: a half-bound Api would
// leave a null in place of a function and fail as a crash somewhere inside a
// backup rather than as a diagnosis here.
Disk::Error bindAll()
{
#define VIRTDISK_BIND_ENTRY_POINT(member, symbol, need)                                                            \
    if (Disk::Error error = bindEntryPoint(g_api.member, #symbol, VirtDisk::Need::need); !error.ok()) {            \
        return error;                                                                                              \
    }

    VIRTDISK_ENTRY_POINTS(VIRTDISK_BIND_ENTRY_POINT)

#undef VIRTDISK_BIND_ENTRY_POINT

    return {};
}

} // namespace

Disk::Error VirtDisk::loadLibrary()
{
    if (g_module) {
        return {};
    }

    // Use the dll from System32 and nowhere else.
    // The default search would try the directory the tool was started from first, and
    // whoever can write a virtdisk.dll there would then run code in a process that holds
    // the backup repository's keys and administrator rights over the host's disks.
    //
    g_module = LoadLibraryExW(kLibraryName, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!g_module) {
        return Win::failed("failed to load 'virtdisk.dll'", GetLastError());
    }

    if (Disk::Error error = bindAll(); !error.ok()) {
        FreeLibrary(g_module);
        g_module = nullptr;
        g_api = Api{};
        return error;
    }
    return {};
}

const VirtDisk::Api& VirtDisk::api()
{
    return g_api;
}
