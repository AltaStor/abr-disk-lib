// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)
//
// What the users of vsphere-soap-lib in this library share
//
#pragma once

#include <string>

#include <vsphere-soap/Error.hpp>

#include "disk_error.h"

namespace Soap::Detail
{
    // An error of vsphere-soap-lib as one of this library's: "what: why", with the code that stands for the same.
    Disk::Error failed(const std::string& what, const VSphereSoap::Error& error);
}
