# .sip: the SchOS Installation Package

A `.sip` file holds one or more installable systems as **files**, not as a disk
image. The live ISO carries one, and Setup (`cmd/schinst`) installs from it.

The model is WIM, the format Windows installs from. The part of WIM worth copying
is that it is file-based. A block image can only be written to a partition at
least as large as the one it came from, and it carries that partition's free
space and fragmentation with it. A file-based package can be applied to a
partition of any size, on any filesystem, and identical files are stored only
once.

| | |
|---|---|
| on-disk layout | `include/schos/sip.h` |
| reader (every tool's) | `lib/sip/sip.c`, `lib/sip/sha256.c` |
| make, inspect, check, extract | `tools/sip.c`: `sip` on the build machine, `/bin/sip` on SchOS |
| apply onto SchFS | `mkschfs DEV --sip FILE [--image NAME]` |
| install | `cmd/schinst`, which runs the line above when it is given a package |
| tests | `make sip-check` (in `make schfs-check`), `make install-check` |

## Decisions

These were the open questions in `projects/schinst/README.md`.

- **Compression: zstd, one frame per file.** The decoder is already in the tree
  (`ports/zstd`, the same release the kernel's SCFF uses), and it decompresses at
  memory speed whatever level made the frame. The build uses level 19. Compressing
  each file on its own means one file can be read without the others. A file that
  does not get smaller is stored as it is.
- **Several images per package: yes, in the format.** There is an image table
  over one shared blob store, which is WIM's real trick: an install image and a
  recovery image can share their common files for almost nothing. The build
  ships one image, `SchOS`. `sip create` takes `--image` more than once.
- **Mounting a `.sip` directly: not in version 1.** The live system's root has to
  be writable, and it is a SchFS ramdisk for that reason. A read-only `.sip`
  mount would need an overlay above it, which does not exist. The format keeps
  the option open: each blob can be found from the index without reading the
  others.
- **Integrity: SHA-256 everywhere.** It covers the header, both tables, each
  image's index, and each blob's content, which is also the blob's name.
  Nothing a package says is trusted before it is checked. Paths are checked as
  well: no `..`, no absolute paths and no NUL bytes, so a package cannot write
  outside the directory it is applied to.
- **Reproducible output.** The UUID is derived from the indexes and the
  creation time is the newest mtime in the tree, so the same tree always gives
  the same bytes.

## Layout

All integers are little-endian.

```
0            header                        512 bytes; its last 32 are its SHA-256
512          blob data                     one zstd frame per blob, or the bytes as they are
blobs_off    blob table                    64 bytes a blob
             image indexes                 one zstd frame per image
images_off   image table                   256 bytes an image
```

- **Header** (`struct sip_header`): the magic `SchOSSIP`, the version (1), a UUID,
  the creation time, the file's size (to catch truncation), where the two
  tables are, and their SHA-256s.
- **Image** (`struct sip_image`): name, description and version strings; where
  its index is, compressed and decompressed sizes; the number of entries; the
  total size of its files (a progress bar's 100%); the index's SHA-256.
- **Blob** (`struct sip_blob`): its content's SHA-256, offset, stored size,
  size, and method (0 stored as is, 1 zstd).
- **Entry** (`struct sip_entry`, in an image's index): length, type, mode
  (permission bits plus setuid, setgid and sticky), uid, gid, mtime in seconds
  and nanoseconds, size, a reference, then the path and, for a symlink, the
  target. Each entry is padded to 8 bytes.

| type | `ref` |
|---|---|
| directory | -- |
| file | blob number, or `SIP_NOBLOB` if it is empty |
| symlink | -- (the target follows the path; `size` is its length) |
| hard link | the number of the entry it is another name for, which comes earlier |
| character or block device | the device number |
| FIFO | -- |

Entries are in pre-order: a directory comes before everything in it, and names
within a directory are in byte order. Entry 0 is the image's root, a directory
with an empty path. A reader can therefore make each parent before its children
by keeping a stack of open directories, with no lookups (`add_sip()` in
`tools/mkschfs.c`).

Owners are numbers. `sip create` makes everything root's unless an owners file
(`--owners`, the same rules file `mkschfs` reads) says otherwise, or
`--keep-owners` keeps the tree's own owners.

## Applying

`mkschfs DEV --sip FILE` builds the SchFS volume straight from the package, the
same fast path as building from a directory:

- each blob streams through zstd and the SHA-256 check into the file's blocks;
- a blob already written becomes a reflink (the files share blocks, but each
  keeps its own inode);
- a hard link stays a hard link.

A blob that fails its check stops the installation with the file's name. It is
never written half-checked. Applied to the build's live root, the result is
block-for-block the size of the image built from the directory (116,335 blocks).

`sip extract FILE DIR` does the same onto any filesystem through ordinary calls
(`open`, `symlink`, `link`, `mknod`, `chown`, `chmod`, `utimensat`), setting
directories' times last.

## The live ISO

The ISO does **not** carry a package. It used to: `make iso` put
`build/schos.sip` into the live image at `/usr/lib/schinst/schos.sip`, and Setup
installed from it. That was the system twice -- once as the live image inside
the kernel (SCFF, ~160 MB) and again as the package inside that image
(~140 MB) -- which doubled the live kernel, the memory a live boot takes, and
the ISO (907 MB, too big for a CD).

Setup installs from `/dev/liveimg` instead: the live image exactly as built,
which the kernel holds compressed for the whole boot anyway and serves again as
a read-only block device (`kernel/dev/ramdisk.c`). Setup mounts it at
`/mnt/schinst-src` and runs `mkschfs DEV --sysroot /mnt/schinst-src
--keep-owners`, so the result is file-based, fits a partition of any size, and
has none of this session's changes. The live kernel is about 160 MB and the ISO
about 480 MB.

What `.sip` is still for: capturing a system (`sip create` on SchOS), carrying
SchOS somewhere other than its own medium, and installing from such a package
-- Setup offers one as a source whenever it finds one at
`/usr/lib/schinst/schos.sip` or is given `--sip FILE`. `make sip` builds one,
and `make iso ISO_SIP=1` still embeds it, for testing that path.

## Using it

```
sip create schos.sip --image SchOS build/aroot/root --owners build/aroot/owners --version 0.1
sip info schos.sip
sip list schos.sip | less
sip verify schos.sip                 # every index and every blob, SHA-256 checked
sip extract schos.sip /mnt/somewhere
```

On SchOS, `sip create` works too: it captures a running system into a package
the way WIM's capture does.
