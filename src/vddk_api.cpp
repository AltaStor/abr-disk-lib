// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)
//
// Runtime binding of the VMware VDDK
//
#include "vddk_api.h"

#include <filesystem>

#include "vddk_loader.h"

namespace {

Vddk::Api g_api;
bool g_loaded = false;

// What the messages call the library: the file the caller named, or the host's usual name for it.
std::string g_libraryName;

// The loader hands back a void*, which no standard conversion turns into a
// function pointer; reinterpret_cast is the spelling POSIX settles on. The
// destination type comes from the caller, so nothing is being asserted about
// the signature here beyond what vixDiskLib.h already declares.
template <typename Fn>
Disk::Error bindEntryPoint(Fn& entryPoint, const char* symbol)
{
    entryPoint = reinterpret_cast<Fn>(Vddk::Loader::symbol(symbol));
    if (!entryPoint) {
        return Disk::Error(Disk::ErrorCode::NotSupported,
                           g_libraryName + " does not export '" + std::string(symbol) + "'");
    }
    return {};
}

// The bundle's own directory: VixDiskLib_InitEx needs the installation root so it
// can find the transport plugins.
std::string g_installRoot;

void rememberInstallRoot()
{
    const std::string origin = Vddk::Loader::origin();
    if (origin.empty()) {
        return;
    }

    // The libraries live in lib64 of the installation, or in bin on Windows;
    // VixDiskLib_InitEx wants the directory above it. A layout that keeps them in
    // the root is taken as-is.
    std::filesystem::path directory(origin);
    const std::string leaf = directory.filename().string();

    g_installRoot = (leaf == "lib64" || leaf == "lib32" || leaf == "bin")
                        ? directory.parent_path().string()
                        : directory.string();
}

// Binding stops at the first missing symbol: a half-bound Api would leave a
// null in place of a function and fail as a crash somewhere inside a backup
// rather than as a diagnosis here.
Disk::Error bindAll()
{
#define VDDK_BIND_ENTRY_POINT(member, symbol)                                        \
    if (Disk::Error error = bindEntryPoint(g_api.member, #symbol); !error.ok()) {    \
        return error;                                                                \
    }

    VDDK_ENTRY_POINTS(VDDK_BIND_ENTRY_POINT)

#undef VDDK_BIND_ENTRY_POINT

    return {};
}

} // namespace

Disk::Error Vddk::loadLibrary(const std::string& directory, const std::string& file)
{
    if (g_loaded) {
        return {};
    }

    g_libraryName = file.empty() ? std::string(Loader::libraryName()) : file;
    std::string reason;
    if (!Loader::open(directory, file, reason)) {
        const std::string from = file.empty() && !directory.empty() ? " from '" + directory + "'" : std::string();
        return Disk::Error(Disk::ErrorCode::NotSupported,
                           "failed to load '" + g_libraryName + "'" + from + ": " + reason)
            .withHint(Loader::searchHint());
    }

    if (Disk::Error error = bindAll(); !error.ok()) {
        Loader::close();
        g_api = Api{};
        return error;
    }

    rememberInstallRoot();
    g_loaded = true;
    return {};
}

const std::string& Vddk::installRoot()
{
    return g_installRoot;
}

const Vddk::Api& Vddk::api()
{
    return g_api;
}
