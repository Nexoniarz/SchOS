# Applications as bundles, and a filesystem with two faces

**Status: proposed 2026-11-16, not started.** The owner's idea, to begin once the
current work is committed and the open signal-mask bug (roadmap.md, "Unfinished") is
closed. Nothing here is built. The format decisions are made (§6); compatibility with macOS and GNUstep is §5.

The model is NeXTSTEP, as kept alive by macOS and GNUstep: **an application is one
folder** that holds its program, its resources and its description. Installing it is
copying the folder, moving it is moving the folder, and uninstalling it is deleting
the folder. Nothing is scattered across `/usr/bin`, `/usr/share` and `/etc`, and
nothing has to be told where it went.

That fits what SchOS already says about itself: [schapi.md](schapi.md) sets out to be
a NeXTSTEP/macOS-shaped *system* with POSIX as one personality, and Window Maker, the
desktop SchOS ships, is NeXTSTEP's own descendant and already treats GNUstep `.app`
folders as applications.

---

## 1. The filesystem: Unix underneath, NeXT on top

macOS does not replace the Unix hierarchy. `/bin`, `/usr`, `/etc` and `/var` are all
there; the Finder simply does not show them, and the NeXT layout sits beside them for
everything a person sees. SchOS does the same, and for a stronger reason: the root is
an **apk root** ([packages.md](../architecture/packages.md)), and every Alpine package
puts its files where the FHS says. The FHS stays complete and unchanged.

What is added, at the top level:

| Path | What it holds | The NeXT idea |
|---|---|---|
| `/System/Applications/` | applications that come with SchOS | the system domain |
| `/System/Library/` | the system's own resources: fonts, wallpapers, sounds, bundle types, frameworks | |
| `/Applications/` | applications installed on this machine, for everyone | the local domain |
| `/Library/` | this machine's resources and settings, for everyone | |
| `/Users/<name>/` | home directories, each with `Applications/` and `Library/` | the user domain |
| `/Volumes/` | removable and other mounted disks | |

Every bundle, font or resource lookup searches the **domains in order**: user, then
local, then system. A user can override anything for themselves without touching the
machine, and the machine without touching the system. That ordering is NeXT's, and it
is the part worth copying exactly.

Where the two layouts overlap:

- **Home directories: `/Users` is real and `/home` points at it.** Alpine's `adduser`
  defaults to `/home`; a symlink keeps every script that says `/home` working, and
  `/etc/passwd` names `/Users/...`. (macOS does the same with `/home` and its automounter.)
- **Mounts: `/Volumes`, with `/media` pointing at it**, for the same reason.
- **`/System` is read-only to everybody but the system's own updates.** It is where the
  next SchOS release writes, and nothing else should.
- **SchOS's own data moves into `/System/Library`** as it is touched: the Niveus fonts,
  wallpapers, the logo. Alpine's stay where Alpine put them.

**Hiding the Unix half** is the file manager's job, not the filesystem's. A list in
`/System/Library/CoreServices/hidden` (or a SchFS attribute on each directory, which
SchFS already supports) names what a graphical browser does not show by default: `bin`,
`dev`, `etc`, `lib`, `proc`, `sbin`, `sys`, `usr`, `var`... A shell sees everything.

No spaces in system paths: macOS has `/Library/Application Support`, and every shell
script that forgets to quote pays for it. SchOS uses `ApplicationSupport` and the like.

---

## 2. The bundle

```
Calculator.app/
└── Contents/
    ├── Info.plist            what it is: name, identifier, version, executable, icon, document types
    ├── MacOS/                the program's folder, macOS's name (§6)
    │   └── Calculator        the program
    ├── Resources/
    │   ├── Calculator.png    the icon
    │   └── ...               images, sounds, translations, help
    ├── Frameworks/           libraries only this application uses
    └── PlugIns/
```

**macOS's `Contents/` layout, not GNUstep's flat one** (§6). It is the one
people know, it keeps the bundle's top level to a single entry, and tools can tell an
application from an ordinary folder that happens to end in `.app` by the presence of
`Contents/Info.plist`. GNUstep's flat bundles (`Foo.app/Foo`, `Foo.app/Resources/Info-gnustep.plist`)
are still **read**, so GNUstep applications work unchanged.

**A bundle carries what it needs.** A SchOS application is a static musl program (as
every Finch program already is, [finch.md](../architecture/finch.md)) or a dynamic one
whose private libraries are in `Contents/Frameworks/`, found through an rpath of
`$ORIGIN/../Frameworks`, which musl's loader honours. A bundle that depends on Alpine
packages says so in `Info.plist` (`SchOSRequiredPackages`), and installing it can offer
to `apk add` them. Self-contained is the default, because self-contained is what makes
"copy it to install it" true.

### `Info.plist`

The keys are macOS's, so a bundle description reads the same here as there:

| Key | Meaning |
|---|---|
| `CFBundleIdentifier` | reverse-DNS name, unique: `org.schos.Calculator` |
| `CFBundleName`, `CFBundleDisplayName` | what the user sees |
| `CFBundleExecutable` | the program in `Contents/MacOS/` |
| `CFBundleIconFile` | the icon in `Resources/` |
| `CFBundleVersion`, `CFBundleShortVersionString` | build and marketing versions |
| `CFBundleDocumentTypes` | the files it opens: extensions and MIME types, and its role (editor or viewer) |
| `CFBundleURLTypes` | URL schemes it handles |
| `LSMinimumSystemVersion` | the oldest SchOS it runs on |

**Format: XML property lists, and OpenStep text plists read as well** (§6).
XML is what macOS writes and what every plist tool understands. OpenStep's text form is
what GNUstep and Window Maker use; Window Maker already carries a parser for it (WINGs'
`WMReadPropListFromFile`).

---

## 3. The services around bundles

What makes bundles pleasant on macOS is not the folder; it is the small set of services
that know about them. In SchOS terms, in the order they are useful:

1. **`open`**: `open Calculator.app`, `open -a Calculator notes.txt`, `open notes.txt`,
   `open https://...`. Finds the bundle, reads `Info.plist`, runs `Contents/MacOS/<exe>`
   with the document as its argument and the bundle path in the environment. This alone
   makes bundles usable from a shell and from Window Maker.
2. **A bundle registry** (macOS: Launch Services). Which bundles exist in the three
   domains, and which one opens which document type, URL scheme and identifier. It is
   rebuilt when an application folder changes; inotify exists, and SchFS has an
   attribute index (`schfs_index`/`schfs_query`) that can answer "which bundle has
   identifier X" without a separate database.
3. **The desktop sees them.** For each registered bundle, a generated `.desktop` entry
   (so Xorg-era menus, Window Maker's included, list it) and a Window Maker dock icon on
   request. Alpine's programs keep their `.desktop` files; SchOS's applications are
   bundles from the start.
4. **A bundle API for programs**: "where is my bundle, give me resource X, read my
   Info.plist" (macOS: `NSBundle`/`CFBundle`). Small, and written once for C and once
   for Finch, by walking up from `/proc/self/exe` to the enclosing `.app`.
5. **Installing and removing** are copying and deleting, done by the file manager or by
   `cp -R`. A disk image or a `.sip` (roadmap.md §5b) can carry a bundle; nothing else is
   needed.

**Not the kernel.** `exec("/Applications/Foo.app")` stays an error, as on macOS, where
the Finder and `open` start applications and the kernel only ever runs files. Keeping
bundle knowledge out of the kernel is the same rule as SchAPI's (§2 of schapi.md): the
contract lives in a library and in `open`, which can change without a reboot.

**Written in Finch.** `open`, the registry, the plist reader and the bundle API are
exactly the kind of program [finch.md](finch.md) is for: parsing files other people
wrote. The C side of the bundle API is a thin header over the same logic.

---

## 4. The order of work

1. **The layout**, in `tools/posix/mkaroot.sh`: `/System`, `/Applications`, `/Library`,
   `/Users` (with `/home` and root's home handled), `/Volumes`, and the hidden list.
   Checked by booting and by `apk add` still working.
2. **The bundle specification** written into `docs/architecture/bundles.md` before code:
   the layout, the `Info.plist` keys and both plist formats, the domain search order.
3. **The plist reader and `open`**, in Finch, with `test` blocks for both plist formats.
4. **The first bundles**: SchOS's own small applications move into
   `/System/Applications` (an "About This Machine", and wrappers for the Terminal and
   for `WPrefs`, which Window Maker already ships), built by a `make` rule that assembles
   `Contents/`.
5. **The registry and the desktop bridge**: generated `.desktop` entries, Window Maker
   menu and dock.
6. **The bundle API** for C and Finch, and `Frameworks/` with `$ORIGIN` rpaths.
7. **A file manager that knows bundles**: shows an `.app` as one item with its icon,
   hides the Unix half, opens documents through the registry. GNUstep's GWorkspace is
   the obvious candidate if Alpine packages it (to be checked); otherwise one of SchOS's own.

Steps 1 to 4 give the whole idea in a usable form. Everything after makes it nicer.

---

## 5. Compatible with macOS and GNUstep

The owner's aim (2026-11-16): bundles that are not merely *shaped* like macOS's and
GNUstep's but work with them, "because why not". Compatibility comes in four levels,
very different in cost, and each is worth having on its own:

| Level | What works | What it takes | When |
|---|---|---|---|
| **1. The format** | a `.app` made on macOS or GNUstep is recognised, its `Info.plist` read, its icon shown, its program found | §2 and §3 above: the `Contents/` layout, XML and OpenStep plists, macOS's keys | with this plan |
| **2. GNUstep applications** | GNUstep programs (Objective-C, the OpenStep/Cocoa API) build and run on SchOS as native bundles | GNUstep's base, GUI and back-end libraries and an Objective-C runtime (`libobjc2`, built with clang), from Alpine if it packages them or as ports; GNUstep's own `.app` tooling | after steps 1-4 |
| **3. macOS command-line programs** | an x86-64 Mach-O binary from a Mac runs | a Darwin personality: a Mach-O loader and `dyld` in user space, Darwin's system calls, and `libSystem` -- what the Darling project does for Linux | later |
| **4. macOS applications** | a Cocoa `.app` from a Mac runs | AppKit and the rest of Apple's frameworks, which are not open source; level 2's GNUstep is the closest substitute, and what Darling reaches for too | research |

**Level 2 is the real prize** and the natural one: GNUstep *is* the OpenStep API that
Cocoa grew from, Window Maker is from the same family, and a GNUstep program is
already a `.app`. It is ordinary porting work -- libraries, a runtime, a build -- with
no kernel in it.

**Level 3 fits SchOS's design better than it would most systems'.** SchOS already runs
programs under more than one system-call numbering: first-party programs on the native
ABI and everything else on Linux's, chosen per process (`syscall_map`,
[syscalls.md](../architecture/syscalls.md)). Darwin's numbering on x86-64 (Unix calls
in class `0x2000000`, Mach traps in class `0x1000000`) would be a third map, and most Darwin calls are
POSIX calls under other numbers. The large part is not the kernel: it is Mach messaging,
which macOS programs use for far more than it looks, and `libSystem` itself.

**The processor.** Macs sold today are ARM (Apple silicon); SchOS is x86-64. Mach-O
binaries for Intel Macs, and the "universal" binaries that carry both, are level 3's
reach; ARM-only ones need instruction translation (QEMU's user mode does it, slowly).
The owner's position: "we don't have that CPU, but we can do it later".

None of this changes §2: a bundle made for SchOS is a SchOS program in a macOS-shaped
folder, and levels 2 to 4 only widen what else can sit beside it in `/Applications`.

## 6. Decided (2026-11-16)

1. **Bundles are written in macOS's layout**: `Foo.app/Contents/{Info.plist, MacOS/, Resources/, Frameworks/, PlugIns/}`.
   GNUstep's flat bundles are read as well.
2. **The program lives in `Contents/MacOS/`**, the name macOS uses.
3. **`Info.plist` is XML**, as macOS writes it; OpenStep text plists are read as well.
4. **Home directories are `/Users/<name>`**, and `/home` is a link to `/Users`.

Still open, and not blocking step 1: how much of SchOS's own data moves into
`/System/Library` at once. The recommendation stands: move it as it is touched.
