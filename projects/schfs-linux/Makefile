# SchFS for Linux: the FUSE driver, mkfs, and the shared checker.
#
#   make            schfs-fuse, mkfs.schfs, schfs_fsck, schfs
#   make test       the comparison suite against ext4, btrfs and xfs (needs
#                   a VM with root; see test/README.md)
#
# Everything compiles the same lib/schfs sources SchOS's kernel does.

CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -Wno-unused-parameter
SCHFS    = ../../lib/schfs
DEPS     = $(wildcard $(SCHFS)/*.c $(SCHFS)/*.h) ../../include/fs/schfs.h
INC      = -iquote ../../include
FUSE    := $(shell pkg-config --cflags --libs fuse3)
# Where libfuse lives, recorded in the binary: libfuse 3.18 is libfuse3.so.4,
# and a driver that finds only the system's 3.17 does not start.
FUSE    += -Wl,-rpath,$(shell pkg-config --variable=libdir fuse3)

all: schfs-fuse mkfs.schfs schfs_fsck schfs

schfs-fuse: schfs-fuse.c $(DEPS)
	$(CC) $(CFLAGS) $(INC) -o $@ schfs-fuse.c $(FUSE) -lpthread

mkfs.schfs: mkfs.schfs.c $(DEPS)
	$(CC) $(CFLAGS) $(INC) -o $@ mkfs.schfs.c

schfs_fsck: ../../tools/schfs_fsck.c $(DEPS)
	$(CC) $(CFLAGS) $(INC) -o $@ ../../tools/schfs_fsck.c

# The command that manages a mounted volume: the very program SchOS ships as
# /bin/schfs, from the same source.
schfs: ../../cmd/schfs/main.c ../../include/uapi/schfs.h
	$(CC) $(CFLAGS) $(INC) -o $@ ../../cmd/schfs/main.c

clean:
	rm -f schfs-fuse mkfs.schfs schfs_fsck schfs

.PHONY: all clean
