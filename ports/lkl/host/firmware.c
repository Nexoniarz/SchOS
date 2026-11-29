// SPDX-License-Identifier: GPL-2.0-or-later
//
// Firmware for Linux in LKL: the host's own files (patch 0006). Linux's
// request_firmware() asks for each path it would try on Linux --
// /lib/firmware/NAME, /lib/firmware/updates/..., with .zst and .xz -- and gets
// SchOS's file at that path. That is where every distribution's firmware
// package puts it (Alpine's linux-firmware-*, Debian's firmware-*, Arch's
// linux-firmware), so installing the package is all it takes. Linux does the
// decompressing.
//
// /usr/lib/firmware is tried too, for packages built for a merged /usr where
// /lib is not a link to it. An extra directory (lkl-pci -F) is tried first.

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <lkl_host.h>

#include "firmware.h"

static const char *extra;

static int open_fw(const char *path, char *got, size_t cap)
{
	static const char lib[] = "/lib/firmware/";
	const char *rel = strncmp(path, lib, sizeof lib - 1) ? NULL : path + sizeof lib - 1;
	int fd;

	if (extra && rel) {
		snprintf(got, cap, "%s/%s", extra, rel);
		if ((fd = open(got, O_RDONLY | O_CLOEXEC)) >= 0)
			return fd;
	}
	snprintf(got, cap, "%s", path);
	if ((fd = open(got, O_RDONLY | O_CLOEXEC)) >= 0)
		return fd;
	if (rel) {
		snprintf(got, cap, "/usr/lib/firmware/%s", rel);
		if ((fd = open(got, O_RDONLY | O_CLOEXEC)) >= 0)
			return fd;
	}
	return -1;
}

static long fw_read(const char *path, unsigned long offset, void *buf,
		    unsigned long len)
{
	char got[1024];
	struct stat st;
	long n = 0;
	int fd = open_fw(path, got, sizeof got);

	if (fd < 0)
		return -ENOENT;             // Linux tries its next path
	if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
		close(fd);
		return -ENOENT;
	}
	if (!buf) {
		// Asked once per file that exists: the line in the log that
		// says which firmware the driver took, and from where.
		printf("lkl-pci: firmware %s (%lld KB)\n", got,
		       (long long)st.st_size >> 10);
		close(fd);
		return st.st_size;
	}
	while ((unsigned long)n < len) {
		ssize_t r = pread(fd, (char *)buf + n, len - n, offset + n);
		if (r <= 0)
			break;
		n += r;
	}
	close(fd);
	return n;
}

void schos_firmware_install(const char *dir)
{
	extra = dir;
	lkl_host_ops.fw_read = fw_read;
}
