// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#define SCHOS_VERSION "0.1.0"
#define SCHOS_KERNEL_NAME "SchIFT"
#define SCHOS_KERNEL_VERSION "0.1.0"

// Linux applications use this number to decide which ABI to try.
#define SCHOS_LINUX_ABI_RELEASE "4.19.0"
#define SCHOS_COMPAT_RELEASE SCHOS_LINUX_ABI_RELEASE "-schift-" SCHOS_KERNEL_VERSION
