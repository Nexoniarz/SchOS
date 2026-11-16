// The few filesystem constants every layer shares.
//
// This was the on-disk format of v1, the filesystem SchOS started with:
// superblock, dinode, extents, the HTree directory layout and the redo log's
// sizes. v1 was deleted on 2026-11-16 (kernel/fs/inode.c says what replaced
// fs.c); SchFS's format is include/fs/schfs.h and FAT's is the FAT
// specification. What is left here is not anybody's format.

#ifndef FS_H
#define FS_H

// Buffer-cache block size. Matches SCHFS_BLKSIZE deliberately.
//
// This was 1024, inherited from xv6, while a SchFS block is 4096 -- so every
// SchFS block cost *four* bread() calls, and each bread() is one IDE request
// with its own interrupt, sleep and wakeup. Loading the 800 KB toybox binary
// meant ~800 round-trips, which is why every command took about two seconds:
// `seq 1 200`, which touches no file and prints nothing, cost the same 2.0s as
// `cat /bin/toybox`, because both are dominated by exec() reading the same
// binary. `ls | wc -l` cost exactly double, loading it twice.
//
// At 4096 a SchFS block is one request. Keep the two equal.
#define BSIZE    4096  // block size

// struct inode's rwmode: may it be read (2) and written (1) at all, below the
// permission bits. A v1 field that SchFS and FAT still set; see file.c.
#define RW   3

// struct inode's addrs[] is NDIRECT + 3 words, a v1 field kept because the
// native struct stat carries a copy and in-tree programs are built against it.
// Nothing gives it a meaning.
#define NDIRECT  12

#endif // FS_H
