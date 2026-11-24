---
name: schos-finch-programs
description: SchOS programs can be written in Finch (cmd/<name>/main.fch, static musl); httpd is the first; the importer fix and the TCP reset lesson
metadata:
  type: project
---

On 2026-11-16 the owner unfroze Finch-in-SchOS ("a real and good language ... in places of apps and some
really unstable parts of SchOS"). Built: `cmd/<name>/main.fch` + name in `FINCH_CMDS` → static musl
binary via `finch build --target x86_64-unknown-linux-musl` with FINCH_CC pointing clang at
`build/ports/musl/prefix` (`-nostdlibinc`, not `-nostdinc`). `make finch` bootstraps the compiler from
FINCH_SRC (default `../Projects/Finch_IDE/Finch-main`, a zip download, **not a git repo**). `make
finch-test` runs the test blocks on the host. Described in docs/architecture/finch.md; what is left in
docs/architecture/finch.md (open items in docs/plan/roadmap.md §4b).

**Why:** the kernel stays C; Finch is for userspace programs that parse untrusted input first.

**How to apply:**
- Moving a program deletes its main.c. One implementation, never a C fallback.
- Verify on SchOS by booting the ISO and driving it, not only on the host: httpd passed every host test and still lost
  its response bodies on SchOS.
- Any TCP server must read its input before close(): unread input makes lwIP (like Linux) send RST and drop
  queued output.
- The local Finch has an importer fix (tag-only structs like musl's sockaddr_in were never defined) that must go
  upstream to github.com/Nexoniarz/Finch.
- Not schinit first: a Finch runtime-error exit in PID 1 takes the machine down.

Booting the ISO headless: build/OVMF_VARS.fd boots the EFI shell first; send `FS0:\EFI\BOOT\BOOTX64.EFI` at
`Shell>`. Root has an empty password. See [[schunix-verify-by-driving-shell]].
