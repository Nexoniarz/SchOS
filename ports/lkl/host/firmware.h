/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SCHOS_FIRMWARE_H
#define SCHOS_FIRMWARE_H
/*
 * Let Linux's request_firmware() read the host's /lib/firmware (and
 * /usr/lib/firmware). `dir`, if not NULL, is looked in first, as if it were
 * /lib/firmware. Before lkl_init().
 */
void schos_firmware_install(const char *dir);
#endif
