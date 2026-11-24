// SPDX-License-Identifier: GPL-2.0-or-later
//
// The page cache: one copy of each page of a file that something has mapped,
// shared by every process that maps it (kernel/fs/pagecache.c,
// docs/architecture/kernel.md "The page cache").

#pragma once

#include "core/types.h"

struct inode;

// The page at `pgoff` (in pages) of `ip`, read if it is not
// cached, with one more mapping counted against it. 0 when there is no memory
// or no room. Sleeps: process context, no spinlocks held, ip not locked.
char *pagecache_map(struct inode *ip, uint64 pgoff, int writable);

// A page this process is letting go of. 1 if it was a cache page (its count
// is dropped, and it is not the caller's to free); 0 if it was not, and the
// caller frees it as before. Any context.
int   pagecache_unmap_pa(uint64 pa);

// Another mapping of a cache page, for fork(). 1 if pa is one.
int   pagecache_dup_pa(uint64 pa);
int   pagecache_is_pa(uint64 pa);
void  pagecache_mark_writable(uint64 pa);

// Writable shared mappings' pages written back to ip. Takes ip's lock; process
// context. msync, munmap and exit call it.
int   pagecache_flush(struct inode *ip);

// Copy the cached prefix of a read, with the inode locked. Zero on a miss.
int   pagecache_read(struct inode *ip, int user, uint64 dst, uint64 off, uint n);

// The file is about to be read or written through readi/writei, with ip
// locked: changes made through a shared mapping reach the file first, and a
// write refreshes the pages it changed.
int   pagecache_before_io(struct inode *ip, uint64 off, uint n);
void  pagecache_after_write(struct inode *ip, uint64 off, uint n);

// The file shrank, or is gone: its pages past the end, or all of them, leave
// the cache (a page still mapped is freed when its last mapping goes).
void  pagecache_truncate(struct inode *ip, uint64 newsize);
void  pagecache_forget(uint dev, uint64 inum);

// A clean cached page the allocator may immediately reuse under pressure.
char *pagecache_reclaim(void);

void  pagecache_stats(uint64 *pages, uint64 *mapped, uint64 *reclaimable);
