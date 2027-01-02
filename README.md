# abr-disk-lib

Disk sources and targets for the AltaStor backup tools, behind two small
interfaces: `IDiskReader` for the read side of a backup and `IDiskWriter` for
the write side of a restore. 
Offsets and lengths are bytes, so a copy loop is the same whatever it is copying.

It is the bottom layer of `abr-vhdx-tool`, `abr-vmdk-tool` and other utils.

## What it reads and writes

| Disk | Classes | Header | Local | Remote | Targets |
|---|---|---|---|---|---|
| Plain file, disk or volume device | `FileDiskReader`, `FileDiskWriter` | `disk_device.h` | a path or a device (`/dev/sdb`, `\\.\PhysicalDrive2`, `\\.\E:`) | a path on an NFS mount or an SMB share | all |
| Hyper-V VHD, VHDX, AVHDX | `Vhdx::DiskReader`, `Vhdx::DiskWriter` | `vhdx_disk.h` | a path on the host | a UNC path on an SMB 3 share, with `Vhdx::ShareCredentials` or the process's own logon | Windows |
| VMware VMDK | `Vddk::DiskReader`, `Vddk::DiskWriter` (on a `Vddk::Session`) | `vddk_disk.h` | a `.vmdk` file | a VM's disk on an ESXi host or a vCenter (`Vddk::ConnectParams::host`) | Linux, Windows |
| VMware VMDK, no VDDK | `Soap::DiskReader`, `Soap::DiskWriter` | `soap_disk.h` | | a VM's disk on an ESXi host or a vCenter, over the vSphere SOAP API and HTTPS (vsphere-soap-lib) | Linux; Windows on request |
| NBD export, read only | `Nbd::DiskReader` | `nbd_disk.h` | a Unix socket and an export name, such as a Proxmox VE backup export | an NBD URI (`nbd://host/export`) | Linux |

Every class is default constructed and then `open()`ed. `openFileReader`,
`openFileWriter`, `Vhdx::openReader`, `Vhdx::openWriter` and
`Vddk::Session::openReader`/`openWriter` are the same classes behind a
`std::unique_ptr` to the interface, for a caller that only wants the interface.

```cpp
#include "vhdx_disk.h"

Vhdx::DiskReader disk;
if (Disk::Error error = disk.open(R"(\\hv01\vms\web\web.vhdx)", /* changeId */ {}, {"CORP\\backup", password});
    !error.ok()) {
    log(error.message());
    return error.code();
}

std::vector<ByteRange> ranges;
Disk::Error error = disk.dataRanges(ranges);              // the whole disk, or what changed since changeId
if (error.ok()) {
    error = disk.read(ranges[0].offset, 4096, buffer);
}
```

### Errors and messages

Every call that can fail returns a `Disk::Error` ([disk_error.h](inc/disk_error.h)), which the compiler does not let a
caller drop unseen: a code to branch on, a one-line message, sometimes a hint on what the user can do, and the number
the system gave. The library never writes to the terminal.

What it has to say while a call succeeds, such as the transport a VMDK is read over or a snapshot it could not remove,
goes to the function given to `Disk::setMessageSink()`, and nowhere without one. vsphere-soap-lib has a log of its own,
which a program sets up itself or sends the same way with `Soap::forwardLibraryLog()`.

### Stopping

`setStopToken()` takes a `std::stop_token`, best before `open()`. Once it is stopped, every call fails with
`ErrorCode::Cancelled`, and a wait for a vSphere or an NBD server, for the creation of a fixed VHDX or for a rate limit
ends within half a second or so. Some calls cannot be interrupted, and a stop takes effect after them: one read or write
of a file or a device, attaching a VHDX, and everything the VDDK does, its connect included.

The destructor of a writer that did not finish cleans up: a new VMDK or VHDX is deleted again. Over SOAP that takes one
or two seconds after a stop. After a connection that broke it takes about a minute, in which ESXi keeps the disk open.

A disk that was being overwritten stays as it is after a stop, in part old and in part new, and has to be written again
before it is used. Over SOAP its data file even ends where the upload did. ESXi keeps that file open for about a minute
too, so a restore that is started again at once waits in `finish()` until the change tracking of the disk can be reset.

### Empty ranges

`IDiskWriter::writeZeros()` makes a range read as zeros in the cheapest way the target has:

| Target | What it does |
|---|---|
| file | nothing past its end, and a hole inside it where the file system has them |
| device on Linux | the device's own way to zero or unmap a range, or zeros where it has none |
| device on Windows | writes zeros |
| VHD, VHDX | nothing in the part of a disk it created that was not written yet; zeros elsewhere |
| VMDK, VDDK | the same, when `Vddk::DiskWriter::open()` was told that the disk is blank; zeros elsewhere |
| VMDK, SOAP | nothing for a new disk; zeros for one that is overwritten, since that is sent whole |

A Hyper-V disk is reached through the Windows virtual disk service — opened,
attached, and read as the disk device it surfaces as — so it needs Windows and
an elevated process. There is no VHDX parser here, and so no Hyper-V backend
on Linux: reading the format behind the service's back would also mean walking
differencing chains and replaying logs the way Hyper-V does, and getting that
subtly wrong in a backup is worse than not offering it.

`Soap::` reaches the same disks as `Vddk::` with no VMware library at all, but not in the same way. A backup
of a running VM, or of a disk with snapshots, comes from vSphere's export of a snapshot, which streams the disk
whole: reads ascend, and an incremental downloads all of the disk's data to keep its changes. A restore writes a
whole disk, never part of one: it overwrites a powered-off VM's disk in place, or creates a new one, attached
to a VM or placed at a datastore path. [soap_disk.h](inc/soap_disk.h) has the details.

`Vddk::` reads a disk through the VDDK, but the changed areas of an incremental come from the vSphere API, from
`QueryChangedDiskAreas` over vsphere-soap-lib with the session's own host, credentials, VM and snapshot. That takes
a build with the SOAP backend too, and a remote disk: a local VMDK has no incrementals.

Both VMware readers fail with `ErrorCode::ChangeIdRefused`, from `open()` or `dataRanges()`, when vSphere cannot say
what changed since the change id. Another try does not help then, and a full backup does.

`Nbd::` reads an NBD export through libnbd, over one connection. An incremental reads the blocks of a QEMU dirty
bitmap (`qemu:dirty-bitmap:<name>`), and an export without that bitmap is an error rather than a full read. A full
read skips what `base:allocation` reports as reading zero, and reads the whole disk when the server has no allocation
status. A connection negotiates only one of the two contexts, because QEMU broke one that negotiated both while the
bitmap was clean. A rate limit and a discard after each read are optional. The discard frees the fleecing image of a
Proxmox VE backup export, but erases the data of an export of a disk itself, so it is off unless asked for.

The public headers name nothing of Windows', the VDDK's or libnbd's (`win_util.h` and
`win_disk.h` aside, which are the Windows helpers themselves), so
`vhdx_disk.h`, `vddk_disk.h`, `soap_disk.h` and `nbd_disk.h` can be included on any target.
Whether the library behind them carries the backend is `ABR_DISK_HAVE_VHDX` /
`ABR_DISK_HAVE_VDDK` / `ABR_DISK_HAVE_SOAP` / `ABR_DISK_HAVE_NBD` at compile time — defined for whoever
links the library — and `Disk::hasVhdx()` / `Disk::hasVddk()` / `Disk::hasSoap()` / `Disk::hasNbd()`
at run time.

## Building

Three targets, chosen with one parameter:

```bash
git submodule update --init                            # vsphere-soap-lib, for the SOAP backend
cmake -S . -B build -DABR_DISK_TARGET=linux            # Linux, natively
cmake -S . -B build -DABR_DISK_TARGET=windows          # Windows, natively (MSVC, or MinGW under MSYS2)
cmake -S . -B build -DABR_DISK_TARGET=windows-cross    # Windows, from Linux, with MinGW-w64
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

or the presets of the same names, each with a build directory of its own:

```bash
cmake --preset windows-cross && cmake --build --preset windows-cross
```

| Parameter | Values | Default | |
|---|---|---|---|
| `ABR_DISK_TARGET` | `auto`, `linux`, `windows`, `windows-cross` | `auto` | `auto` is the host's own compiler, or whatever a `CMAKE_TOOLCHAIN_FILE` on the command line targets. A target the host cannot build is refused, not approximated. |
| `ABR_DISK_WITH_VHDX` | `AUTO`, `ON`, `OFF` | `AUTO` | The Hyper-V backend. `AUTO` is on for a Windows target. `ON` for any other target is an error. |
| `ABR_DISK_WITH_VDDK` | `AUTO`, `ON`, `OFF` | `AUTO` | The VMware backend. `AUTO` is on when `VDDK_DIR` has the headers, for a Linux or a Windows target. |
| `VDDK_DIR` | a path | empty | An extracted VDDK, or the developer kit or source tree of [LibreVDDK](https://github.com/AltaStor/librevddk). Only `include/vixDiskLib.h` is needed to build: the library is bound at run time. Both headers lay the structures out for Windows themselves. |
| `ABR_DISK_WITH_SOAP` | `AUTO`, `ON`, `OFF` | `AUTO` | The VMware backend without the VDDK. `AUTO` is on for a non-Windows target when the `vsphere-soap-lib` submodule is there; on Windows it has to be asked for. Boost and pugixml are found installed or fetched by that library. |
| `VSPHERE_SOAP_LIB_DIR` | a path | `vsphere-soap-lib/` | Another checkout of vsphere-soap-lib, see [below](#one-vsphere-soap-lib). |
| `ABR_DISK_WITH_NBD` | `AUTO`, `ON`, `OFF` | `AUTO` | The NBD backend. `AUTO` is on for a Linux target when pkg-config finds libnbd 1.18 or later (`libnbd-dev` on Debian and Ubuntu). `ON` without it, or for another target, is an error. |
| `ABR_DISK_BUILD_TESTS` | `ON`, `OFF` | `ON` standalone, `OFF` in a tool | The self-test. |

`ABR_DISK_TARGET` changes the toolchain, which CMake reads once per build
directory: use a fresh directory per target, as the presets do.

`windows-cross` needs `x86_64-w64-mingw32-g++` on `PATH` (the `-posix` flavour
on Debian and Ubuntu, `g++-mingw-w64-x86-64-posix`). A cross-built self-test
is a Windows program; it is built, and run by `ctest` only when
`CMAKE_CROSSCOMPILING_EMULATOR` names something like `wine`.

With the NBD backend, `ctest` also runs `test/nbd-selftest.sh`, which reads `qemu-storage-daemon` exports of a small
qcow2 with a dirty bitmap. It needs `qemu-storage-daemon`, `qemu-img` and `qemu-io` (`qemu-utils`) and `nbdinfo`
(`libnbd-bin`), and is left out without them.

## Using it from a tool

In the tool's `CMakeLists.txt`, after the directory-level settings its targets inherit:

```cmake
include("${ABR_TOOLS_LIB_DIR}/cmake/backuplib.cmake")
include("${ABR_TOOLS_LIB_DIR}/cmake/disklib.cmake")       # declares ABR_DISK_LIB_DIR

set(ABR_DISK_WITH_VHDX ON CACHE STRING "" FORCE)          # the backend this tool is for

add_subdirectory("${ABR_BACKUPLIB_DIR}" backuplib_build)
add_subdirectory("${ABR_DISK_LIB_DIR}" abr_disk_lib_build)
add_subdirectory("${ABR_TOOLS_LIB_DIR}" abr_tools_lib_build)
```

Added that way the library has no `project()` of its own and decides nothing
about the toolchain: it is built for whatever the tool targets.
`ABR_DISK_TARGET` is not read.

`ABR_DISK_LIB_DIR` is `<tool repo>/abr-disk-lib`, or failing that a checkout
beside the tool's repository, or whatever `-DABR_DISK_LIB_DIR=` names.

Anything else needs only the target:

```cmake
add_subdirectory(/path/to/abr-disk-lib abr_disk_lib_build)
target_link_libraries(my-program PRIVATE abr-disk-lib)
```

### One vsphere-soap-lib

A program that uses vsphere-soap-lib itself builds this library against its own checkout, with `VSPHERE_SOAP_LIB_DIR`,
so that there is one copy in the program. Two rules keep the versions together:

- A product names only commits that are on `main` of vsphere-soap-lib, and never one of a branch.
- Its checkout contains the commit that the submodule here names. It may be newer. The configure step warns when it
  does not.

### HTTPS servers

A backend that talks to a server over HTTPS, such as the image transfers of an oVirt-compatible API, uses the client
of vsphere-soap-lib: `VSphereSoap::Vim::HttpsRestClient` of the target `VSphereSoap::vsphere-soap-https`. It is linked
already on Linux and on Windows, pins certificates and takes a stop token. libcurl is not a dependency of this library
and does not become one.

## Layout

```
inc/  disk_device.h      IDiskReader / IDiskWriter, the file classes, Disk::
      disk_error.h       Disk::Error and the message sink
      vhdx_disk.h        Vhdx:: -- Hyper-V
      vddk_disk.h        Vddk:: -- VMware through the VDDK
      soap_disk.h        Soap:: -- VMware through the SOAP API
      nbd_disk.h         Nbd:: -- NBD exports through libnbd
      win_util.h         Win:: helpers (Windows only)
      win_disk.h         Win::RawDisk, raw disk and volume access (Windows only)
src/  file_disk.cpp           the exported file classes
      file_disk_posix.cpp     ... over a descriptor, and the Linux sector size query
      file_disk_windows.cpp   ... over a handle, files and devices
      win_util.cpp, win_disk.cpp
      vhdx_disk.cpp, virtdisk_api.{h,cpp}        virtdisk.dll, bound at run time
      vddk_disk.cpp, vddk_api.{h,cpp}            the VDDK, bound at run time
      vddk_loader.h, vddk_loader_{posix,windows}.cpp
      vddk_vadp.{h,cpp}       changed areas through the vSphere API
      soap_disk.cpp           Soap::, over vsphere-soap-lib
      soap_detail.h           what the users of vsphere-soap-lib share
      nbd_disk.cpp            Nbd::, over libnbd
      disk_detail.h           what the exported classes share
vsphere-soap-lib/             the SOAP backend's library (submodule)
cmake/select-target.cmake     ABR_DISK_TARGET -> a toolchain
      check-soap-version.cmake  whether another vsphere-soap-lib is recent enough
      mingw-w64-x86_64.cmake  the cross toolchain
test/selftest.cpp
     nbd_read.cpp, nbd-selftest.sh   the NBD backend against qemu-storage-daemon
```

## What has been tested

- **Linux, native:** the self-test; `abr-vmdk-tool` built on the library, with
  a file backup and restore and a VDDK backup and restore of a local VMDK.
  Incrementals of a vCenter VM's disk at a snapshot, with the changed areas
  from the vSphere API and the data read through VDDK 9.1 and through a VDDK 8
  library, which read the same areas.
- **vSphere 8, over SOAP and LibreVDDK:** new and overwritten disks with empty ranges, read back at a snapshot; stops
  while a disk is opened, read, uploaded, overwritten and finished; an upload whose connection broke; an overwrite
  started again right after a stopped one.
- **NBD, Linux:** the self-test against `qemu-storage-daemon` from QEMU 10.0 with libnbd 1.22: full reads, a dirty
  bitmap, a missing bitmap, an NBD URI, the rate limit, the discard, and a stop while the server is slow or silent.
- **Windows, cross:** everything compiles and links, including `abr-vhdx-tool.exe`. On a Hyper-V host the self-test
  passes, a VHDX is created with empty ranges and read back, and a stop ends the creation of a fixed disk.
- **Windows, native (MSVC):** not built yet.

## Authors and license

abr-disk-lib is developed by [AltaStor.com](https://altastor.com), copyright © 2026 Norvitex OÜ.
It is licensed under the [Apache License, Version 2.0](LICENSE), marked in the source files with an
`SPDX-License-Identifier: Apache-2.0` line.
A redistribution keeps the attribution in [NOTICE](NOTICE).

[vsphere-soap-lib](vsphere-soap-lib), behind the SOAP backend, is AltaStor.com's as well, under the same license, and
lists the licenses of its own dependencies.

The VMware Virtual Disk Development Kit is neither part of this repository nor redistributed with the library.
Its headers are needed to build the VDDK backend, and the library is loaded at run time from wherever it is installed,
under the license it is downloaded with.
[LibreVDDK](https://github.com/AltaStor/librevddk), a free and open-source drop-in replacement for VMware's library,
can take its place in both: its developer kit has the headers to build with, and its library is loaded in place of
VMware's.

The Windows virtual disk API behind the Hyper-V backend is part of Windows.
