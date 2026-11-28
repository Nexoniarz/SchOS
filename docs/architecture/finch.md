# Finch programs

SchOS's own programs can be written in **Finch**, the author's language
(<https://github.com/Nexoniarz/Finch>), instead of C. The kernel stays C.
`httpd`, `open` and `lsregister` are Finch programs shipped in the live image.
The latter two use the shared bundle and property-list code in `lib/finch/`.

---

## What a Finch program is on SchOS

A **static musl executable**, the same thing `su` and `passwd` are. The Finch
compiler emits LLVM IR. clang compiles that and Finch's runtime (`runtime/finch_rt.c`,
carried inside the compiler), and lld links the result against the musl in
`build/ports/musl/prefix`, the same libc every other musl program here uses.
Nothing on SchOS knows or cares which language a binary started in. No interpreter,
no runtime package and no new system call is involved.

What a program gets from Finch that it does not get from C:

- every array and string index checked, every string carrying its length
- no `free` to forget and no use-after-free: lists, text and structs are values,
  freed at the end of their block
- no silent narrowing and no signed/unsigned mixing
- errors as values (`int(s) or 0`, `try`), so a failure has to be handled where it happens
- `test "..." { }` blocks next to the code, run on the build machine

A runtime check that fails stops the process with the file and line. In a
program built around one process per request, as `httpd` is, a malformed request
therefore costs one child process. In C it could have written past a buffer.

## Building

```sh
nix-shell                      # clang 21, lld and libclang (shell.nix)
make finch                     # bootstrap the compiler from FINCH_SRC, once
make build/cmd/httpd           # or just `make` / `make iso`: Finch programs are part of CMDS
make finch-test                # each Finch program's test blocks, on the host
```

`FINCH_SRC` is a checkout of the Finch repository and defaults to
`../Projects/Finch_IDE/Finch-main`. `make finch` runs its `bootstrap/build.sh`
there: three stages from the committed seed, the last two checked to produce
identical IR. `FINCH=/path/to/finch` uses a compiler built elsewhere. The compiler
is not vendored into this tree.

The rule in the Makefile is
`$(BUILD)/cmd/%: cmd/%/*.fch → finch build --target x86_64-unknown-linux-musl`,
with `FINCH_CC` pointing clang at musl:

```
clang --target=x86_64-unknown-linux-musl -fuse-ld=lld --sysroot=$(MUSLPREFIX) \
      -nostdlibinc -isystem $(MUSLPREFIX)/include -static
```

Two details in that line matter:

- **`--target linux` would be wrong.** It means glibc, so the binary links the
  host's libc and does not start on SchOS.
- **`-nostdlibinc`, not `-nostdinc`.** `-nostdinc` also drops clang's own
  headers, and Finch's runtime needs `<cpuid.h>`. `-nostdlibinc` drops only the
  host libc's headers. Finch's C importer asks the same compiler for its search
  path, so `import "netinet/in.h"` reads musl's header and not glibc's.

## Moving a program to Finch

1. Write `cmd/foo/main.fch`. Any other `.fch` files in `cmd/foo/` are its
   modules, and changing one rebuilds the program.
2. `git rm cmd/foo/main.c`. One implementation, never two. A C fallback kept
   "just in case" is a second copy that rots.
3. Add `foo` to `FINCH_CMDS` in `config/userland.mk`. It stays in `CMDS`, which is the
   list of what is installed.
4. Put the logic's tests in `test` blocks, and check the program on SchOS by
   driving it ([testing](../guides/testing.md)), not only on the host.

**Which programs to move.** The ones that parse input they did not write: network
protocols, configuration files, and anything setuid. A program that exists to poke
one ioctl gains nothing. Programs on the `ULIB` path (no libc, linked at
`0x4000`, such as `schinit`, `vgpud` and `ldlsd`) become musl programs when they
move. That is fine for most of them, but **process 1 should not be first**. Move
something whose failure is survivable, run it for a while, then decide.

## What moving `httpd` found

**A bug in Finch's C importer.** A struct declared only by its tag
(`struct sockaddr_in { ... };` with no typedef) was defined only if some function
in the header mentioned it. glibc's `<netinet/in.h>` declares `bindresvport(int,
struct sockaddr_in *)`, so the struct appeared there. musl's declares no such
function, so `sockaddr_in` "did not exist" in affected Finch builds.
`httpd` imports `socket_abi.h`, which gives the system record a typedef and
exports its size for `bind`. This lets those compiler builds use musl's layout.

**A bug the C `httpd` always had.** It read the request line and never the
headers. Closing a TCP socket with unread input sends a **reset**, not a FIN, and
a reset discards whatever of the response is still queued. lwIP does this exactly
as Linux does. On Linux the response is usually on the wire before the reset; on
SchOS a 633-byte page arrived as headers and an empty body, and a 300 KB file
arrived 823 bytes short. `httpd` now reads, bounded at 16 KB, and discards the
headers before it answers. Any server written for SchOS must do the same, in any
language.

## What is not done

- The compiler does not run *on* SchOS. It needs clang and libclang, which
  Alpine packages, and a seed built for musl. See [the roadmap](../plan/roadmap.md#4b-applications).
- There are no generated bindings for SchOS's own interfaces (`/dev/pci`,
  `/dev/netdev`, schinit's protocol). A Finch program sees what musl and
  `include/uapi/` show the C importer, and nothing SchOS-specific has been needed yet.
- `cpuid.h` and the rest of clang's resource headers come from the build
  machine's clang, so `FINCH_CC` assumes clang 21 as the SchOS shell provides it.
