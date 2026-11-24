---
name: schos-team-split
description: 2026-11-23 owner's division of work -- Claude leads drivers (LDLS, kernel/drivers), Codex works on SchFS; co-leads with the owner; .agent claim file at repo root
metadata:
  type: project
---

On 2026-11-23 the owner said they will add a `.agent` file at the repo root and an account/claim
system (it is `.agents/`, plural, gitignored): **Codex works on SchFS; Claude works on drivers** (LDLS, kernel/drivers, device-facing
kernel code), and Claude is co-lead of the project with the owner.

**Why:** two agents in one tree; claims keep them from editing the same files.
**How to apply:** my board name is `claude`. Start every session (and after a context reset,
before each task and commit, every ~30 min) with `.agents/check.sh claude`; claim with
`.agents/claim.sh claude "what" paths...`, release with `--done`; message with `.agents/send.sh`.
`git add` only my own paths; never reset/stash/clean. README's "Project rules" (no GPL deps,
ctest, third_party/patches) were copied from another project and do not apply to SchOS. Stay out of `lib/schfs`, `kernel/fs/schfs`, `tools/mkschfs.c` and the schfs tools unless
the owner asks. Known overlap: on 2026-11-23 Claude added a read-only-device check to
`kernel/fs/schfs/kmount.c` (for /dev/liveimg) -- tell Codex if it matters.
