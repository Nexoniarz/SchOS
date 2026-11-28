/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <netinet/in.h>

/* Older Finch importers need a typedef to expose a tag-only record. */
typedef struct sockaddr_in sockaddr_in;
enum { HTTPD_SOCKADDR_LEN = sizeof(sockaddr_in) };
