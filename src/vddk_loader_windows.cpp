// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)
//
// Loading the VDDK on Windows
//
#include "vddk_loader.h"

#include <windows.h>

#include "win_util.h"

namespace {

constexpr const char* kLibraryName = "vixDiskLib.dll";

HMODULE g_module = nullptr;

// Once it runs, the VDDK loads DLLs of its own by name, its transport plugins and its vSphere access library among
// them, and those import further DLLs of the bundle. Only the process's DLL search path reaches them, so a bundle
// named outright has its directory put there, as a launcher puts it on LD_LIBRARY_PATH on Linux. This also takes the
// current directory out of the search.
bool searchDirectory(const std::wstring& directory, std::string& reason)
{
    if (!SetDllDirectoryW(directory.c_str())) {
        reason = "cannot put '" + Win::narrow(directory) + "' on the DLL search path: "
                 + Win::errorText(GetLastError());
        return false;
    }
    return true;
}

} // namespace

const char* Vddk::Loader::libraryName()
{
    return kLibraryName;
}

bool Vddk::Loader::open(const std::string& directory, const std::string& file, std::string& reason)
{
    if (!file.empty()) {
        // As for a directory below, with the file's own directory. A bare name has none to add.
        const std::wstring path = Win::widen(file);
        const size_t slash = path.find_last_of(L"\\/");
        if (slash != std::wstring::npos && !searchDirectory(path.substr(0, slash), reason)) {
            return false;
        }
        g_module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    } else if (directory.empty()) {
        // The standard search: beside the executable first, then PATH, which
        // is where a VDDK's bin directory is put for the programs that use it.
        g_module = LoadLibraryW(Win::widen(kLibraryName).c_str());
    } else {
        // The altered search path looks for the DLLs vixDiskLib.dll itself
        // imports beside it, in the bundle, rather than beside the executable:
        // they are the bundle's own builds and it expects no others. The DLLs it
        // loads later are found through the directory put on the search path.
        if (!searchDirectory(Win::widen(directory), reason)) {
            return false;
        }
        const std::string path = directory + "\\" + kLibraryName;
        g_module = LoadLibraryExW(Win::widen(path).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    }

    if (!g_module) {
        reason = Win::errorText(GetLastError());
        return false;
    }
    return true;
}

// GetProcAddress hands back a FARPROC, which is no more the entry point's type
// than a void* is; the caller casts it to the type vixDiskLib.h declares.
void* Vddk::Loader::symbol(const char* name)
{
    return reinterpret_cast<void*>(GetProcAddress(g_module, name));
}

std::string Vddk::Loader::origin()
{
    std::wstring path(MAX_PATH, L'\0');

    for (;;) {
        const DWORD length = GetModuleFileNameW(g_module, path.data(), static_cast<DWORD>(path.size()));
        if (length == 0) {
            return {};
        }
        if (length < path.size()) {
            path.resize(length);
            break;
        }
        // Truncated: the path is longer than the buffer.
        path.resize(path.size() * 2);
    }

    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::string() : Win::narrow(path.substr(0, slash));
}

const char* Vddk::Loader::searchHint()
{
    return "No VDDK installation is on the library search path: put vixDiskLib.dll beside the program, "
           "or its directory on PATH; abr-vmdk-tool also takes one from ABR_VMDK_TOOL_VDDK_DIR.\n";
}

// The DLL search path goes back to the system's default with it.
void Vddk::Loader::close()
{
    if (g_module) {
        FreeLibrary(g_module);
        g_module = nullptr;
    }
    SetDllDirectoryW(nullptr);
}
