// SPDX-License-Identifier: GPL-2.0-or-later
// Runs in the QEMU boot display handoff test.
#include "core/types.h"
#include "uapi/user.h"
#include "uapi/fcntl.h"
#include "uapi/posix.h"
#include "uapi/errno.h"
#include "uapi/drm.h"
#include "dev/pciuser.h"
#include "gfx/fb.h"

#define CHECK(expr) do { \
    if (!(expr)) { \
        char error[] = "boot-display-test: " #expr "\n"; \
        write(2, error, sizeof(error) - 1); \
        return 1; \
    } \
} while (0)

int
main(int argc, char **argv)
{
    int count, boot = -1, spare = -1;
    int pci = open("/dev/pci", O_RDWR);
    CHECK(pci >= 0 && ioctl(pci, PCIIOC_COUNT, &count) == 0);
    for (int i = 0; i < count; i++) {
        struct pciuser_info info = { .index = i };
        CHECK(ioctl(pci, PCIIOC_INFO, &info) == 0);
        if (info.boot_display)
            boot = i;
        else if (info.class == 3)
            spare = i;
    }
    CHECK(boot >= 0 && spare >= 0);
    CHECK(ioctl(pci, PCIIOC_CLAIM_BOOT_DISPLAY, &spare) == -EINVAL);
    CHECK(ioctl(pci, PCIIOC_CLAIM, &boot) == -EBUSY);

    int fb = open("/dev/fb0", O_RDWR);
    CHECK(fb >= 0);
    struct fb_fix_screeninfo f;
    CHECK(ioctl(fb, FBIOGET_FSCREENINFO, &f) == 0 && f.smem_len >= 4096);
    volatile unsigned char *view = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fb, 0);
    CHECK((long)view > 0);
    close(fb);
    CHECK(ioctl(pci, PCIIOC_CLAIM_BOOT_DISPLAY, &boot) == -EBUSY);
    CHECK((long)mmap((void *)view, 4096, PROT_READ,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == -EBUSY);

    int pipefd[2];
    char byte = 0;
    CHECK(pipe(pipefd) == 0);
    int child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        close(pipefd[1]);
        CHECK(read(pipefd[0], &byte, 1) == 1);
        (void)view[0];
        return 0;
    }
    close(pipefd[0]);
    CHECK(munmap((void *)view, 4096) == 0);
    CHECK(ioctl(pci, PCIIOC_CLAIM_BOOT_DISPLAY, &boot) == -EBUSY);
    CHECK(write(pipefd[1], "x", 1) == 1);
    close(pipefd[1]);
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);

    CHECK(ioctl(pci, PCIIOC_CLAIM_BOOT_DISPLAY, &boot) == 0);
    struct pciuser_info info = { .index = boot };
    CHECK(ioctl(pci, PCIIOC_INFO, &info) == 0 && info.boot_display && info.claimed);
    fb = open("/dev/fb0", O_RDWR);
    CHECK(fb >= 0 && ioctl(fb, FBIOGET_FSCREENINFO, &f) == -ENODEV);
    CHECK(read(fb, &byte, 1) == -ENODEV && write(fb, &byte, 1) == -ENODEV);
    CHECK((long)mmap(0, 4096, PROT_READ, MAP_SHARED, fb, 0) == -ENODEV);

    int drm = open("/dev/dri/card0", O_RDWR);
    struct drm_version version = { 0 };
    unsigned int request = ((unsigned int)(DRM_IOC_READ | DRM_IOC_WRITE) << 30) |
                           (sizeof(version) << 16) | ('d' << 8) | DRM_NR_VERSION;
    CHECK(drm >= 0 && ioctl(drm, request, &version) == -ENODEV);
    return 0;
}
