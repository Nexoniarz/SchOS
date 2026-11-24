# Application bundles and the domains

An application on SchOS is **one folder**, NeXTSTEP's idea as macOS and GNUstep
keep it: its program, its resources and its description together. Installing
it is copying the folder, moving it is moving it, removing it is deleting it.
This is the specification and the reasoning; what is still open is in
[the roadmap](../plan/roadmap.md#4b-applications).

## The filesystem has two faces

The FHS is complete and unchanged underneath -- the root is an apk root
([packages.md](packages.md)) and every Alpine package puts its files where the
FHS says. Beside it, at the top level:

| Path | Holds | Owned by |
|---|---|---|
| `/System/Applications/` | the applications that come with SchOS | `schos-base` |
| `/System/Library/` | the system's resources: `DesktopPictures/`, `Fonts/` (Instrument Sans), `CoreServices/hidden` | `schos-base` |
| `/Applications/` | applications installed for everyone on this machine; `System` inside it is a link to `/System/Applications` | nobody; `root:wheel 0775` |
| `/Library/` | this machine's resources: `Fonts/`, `ApplicationSupport/`, made when first used | nobody; `root:wheel 0775` |
| `/Users/<name>/` | home directories, root's too (`/Users/root`); `Applications/` and `Library/` inside one are made when first used | the user |
| `/Volumes/` | mounted disks (baselayout's `cdrom`, `floppy`, `usb` live here) | |

- **One place for each thing.** Where Unix and NeXT both have a name, it is
  one directory under the NeXT name and a link under the Unix one: `/home` is
  a link to `/Users`, `/media` to `/Volumes`, `/root` to `/Users/root`, so
  every script that names the old paths keeps working. `adduser` (a wrapper
  over busybox's, `packaging/base/root/usr/sbin/adduser`) gives new users
  `/Users/<name>` in `/etc/passwd`, and `mkaroot.sh` gives root
  `/Users/root`.
- **`/Applications/System`** is `/System/Applications` under a second name, so
  Applications shows everything that can be opened, as on macOS. Lookups do
  not search through a folder that is a link (`lib/finch/bundle.fch`), so the
  system's bundles are found once, in the system domain's place in the order.
- **No folder is made before it is needed.** `/etc/skel` carries no empty
  `Applications/` or `Library/`, and `/Library` starts empty; every lookup
  takes a missing folder for an empty one.
- `/System` is written by SchOS's own updates and nothing else: it is the
  contents of the `schos-base` package. `/usr/share/backgrounds/schos` is a
  link to `/System/Library/DesktopPictures` (and KDE's picture a link into
  it), so the desktop defaults in the base package did not have to change.
- **`/System/Library/CoreServices/hidden`** lists what a graphical file
  browser does not show at the top of the disk: `bin`, `etc`, `usr` and the rest
  of the Unix half. A list for browsers, not a permission; a shell sees all of
  it.
- **No spaces in system paths**: `ApplicationSupport`, `DesktopPictures`,
  `AboutThisMachine.app`. A bundle's display name can have them.
- Fonts are searched in all three domains: `/etc/fonts/conf.d/50-schos-domains.conf`.
  SchOS's own are only in `/System/Library/Fonts`; a link from `/usr/share/fonts`
  as well would have fontconfig list each twice.

`apk add` and `apk fix alpine-baselayout` work on this layout; the links,
`/root` included, survive baselayout's reinstall.

## The domains

Every lookup -- an application by name, the application for a document --
searches **the user's domain, then the local, then the system's**, then
GNUstep's own folders:

1. `~/Applications`
2. `/Applications`
3. `/System/Applications`
4. `~/GNUstep/Applications`, `/usr/local/lib/GNUstep/Applications`, `/usr/lib/GNUstep/Applications`

A user overrides anything for themselves; the machine overrides the system.
Each folder is searched one level deep as well (`/Applications/Utilities/X.app`).

## The bundle

```
Name.app/
└── Contents/
    ├── Info.plist            what it is
    ├── MacOS/<executable>    the program
    ├── Resources/            icon, images, sounds, translations
    ├── Frameworks/           its private libraries
    └── PlugIns/
```

macOS's layout. A folder is a bundle when it has `Contents/Info.plist`; one
that only ends in `.app` is not. **GNUstep's flat layout is read too**:
`Name.app/Resources/Info-gnustep.plist` (or `Name.app/Info-gnustep.plist`) and
the program at `Name.app/<NSExecutable>`; at its barest, `Name.app/Name` alone.

The program is anything SchOS can run: a static or dynamic ELF, or a `#!`
script. A Mach-O program (built on a Mac) is recognised and refused with that
reason; running macOS programs is level 3 [below](#compatibility-with-macos-and-gnustep).

### `Info.plist`

macOS's keys, read as macOS reads them:

| Key | |
|---|---|
| `CFBundleIdentifier` | reverse-DNS, unique: `org.schos.Terminal` |
| `CFBundleName`, `CFBundleDisplayName` | what a person sees (the display name wins) |
| `CFBundleExecutable` | the program in `Contents/MacOS/`; the folder's name if absent |
| `CFBundleIconFile` | in `Resources/`, with or without its extension |
| `CFBundleVersion`, `CFBundleShortVersionString` | build and marketing versions |
| `CFBundleDocumentTypes` | each with `CFBundleTypeExtensions` (`*` for anything) and `CFBundleTypeRole` (`Editor`, `Viewer`, `Shell`, `None`) |
| `CFBundleURLTypes` | each with `CFBundleURLSchemes` |
| `LSMinimumSystemVersion` | compared with `VERSION_ID` in `/etc/os-release` |
| `SchOSRequiredPackages` | SchOS's own: Alpine packages it needs; `open` names the missing ones and the `apk add` that installs them |
| `SchOSReplaces` | SchOS's own: the desktop entries (ids, without `.desktop`) this bundle stands in for; no Linux bundle is made for them |
| `SchOSGeneratedFrom` | set by `lsregister` on the bundles it makes from `.desktop` files; nothing else may set it |

GNUstep's equivalents are read where they mean the same: `NSExecutable`,
`ApplicationName`, `NSIcon`, `NSIdentifier`, `NSTypes` with
`NSUnixExtensions` and `NSRole`.

**Three plist formats are read**, all into the same tree (`cmd/open/plist.fch`):

- **XML**, as macOS writes it -- what SchOS's own bundles use;
- **OpenStep text**, GNUstep's and Window Maker's: `{ a = b; c = (1, 2); }`,
  GNUstep's typed values (`<*I5>`), and `.strings` files, which are
  dictionaries without braces;
- **binary** (`bplist00`), what a bundle built on a Mac usually ships.

Malformed input is an error, never a crash: these are other people's files.

### Which application opens a document

The bundle with the strongest claim on the extension, and among equal claims
the first in domain order. An exact extension beats `*`; an editor beats a
viewer beats `None`. URLs go to the first bundle that lists the scheme.

## `open`

macOS's command (`cmd/open`, in Finch):

```
open Name.app                    start a bundle
open notes.txt                   with the application that claims .txt
open https://...                 with the one that claims the scheme
open -a Terminal [files]         an application by name from any domain (any case, ".app" optional)
open -b org.schos.Terminal       by identifier
open -W ...                      wait for it, and exit with its status
open X.app --args a b            arguments for the program itself
open --which notes.txt           the application it would use, as "name<TAB>bundle"; nothing is opened
open --candidates notes.txt      every application, as "claim<TAB>name<TAB>bundle", the claims first
```

The program runs in a session of its own with `SCHOS_BUNDLE` set to its
bundle, documents passed as absolute paths. `open` returns once the exec has
succeeded -- a close-on-exec pipe tells it so -- and a program that cannot be
started is an error from `open`, not a silent nothing. The kernel knows nothing
of bundles: `exec("X.app")` is an error, as on macOS.

## The desktop knows them: `lsregister`

Named after macOS's. There is no database to go stale: `open` searches the
domains each time, and so does the menu.

- **Window Maker's root menu** has *Applications*, a pipe menu
  (`OPEN_PLMENU, "|| lsregister -menu"`) rebuilt every time it is opened, so
  a bundle copied into `/Applications` a second ago is in it. The system's
  own bundles are on the menu by name, then Window Maker's own entries.
- **The dock** starts with Terminal and Files beside Window Maker's
  preferences, each started through `open`.
- **Desktop entries** for every other desktop's menus:
  `/usr/local/share/applications/schos-<id>.desktop` for the local and system
  domains (when the user may write there), `~/.local/share/applications` for
  their own. Only `schos-*` files are ever written or removed. `Exec=` goes
  through `open -a`.
- **Window icons**: a bundle's `SchOSWindowClass` (`instance.Class`, which its
  program sets with `-name` or `XSetClassHint`) gets the bundle's icon in
  Window Maker's `WMWindowAttributes`, through `wdwrite`, with
  `AlwaysUserIcon` so a program's own icon does not replace it.

- **Linux programs are applications too.** Every program a package lists in
  `/usr/share/applications` gets a bundle in **`/Applications/Linux`**, so
  Firefox is in Applications as Firefox. See below.

`.xinitrc` runs `lsregister` before Window Maker, so all of this is current at
every login.

### Applications from packages

A `.desktop` file is how a package tells a desktop what it offers. `lsregister`
makes each one a bundle:

```
/Applications/Linux/NetSurfWebBrowser.app/Contents/
    Info.plist           from the .desktop file: name, identifier org.schos.linux.<id>,
                         document types from its MimeType (through shared-mime-info's
                         globs), URL schemes from x-scheme-handler/*, StartupWMClass
    MacOS/netsurf        a link to /usr/bin/netsurf
    Resources/icon.png   a link to the package's largest PNG icon
```

- The program is **a link to the real one** when the command is just the
  program. When it needs arguments, `MacOS/` holds a two-line script that
  passes the documents on (`%f %F %u %U`); a `Terminal=true` program's script
  opens it in Terminal.
- Skipped: entries hidden from menus (`NoDisplay`, `Hidden`), those for another
  desktop only (`OnlyShowIn`), those whose program is not installed, and those a
  system bundle stands in for -- `SchOSReplaces` in its `Info.plist` lists the
  desktop entries (Terminal.app replaces `xterm` and `uxterm`, WPrefs.app
  `WPrefs`).
- Each carries **`SchOSGeneratedFrom`**, and only a bundle with that key is
  ever rewritten or removed: anything a person puts in `/Applications/Linux`
  is theirs. A bundle is rewritten only when it would differ.
- Folder names drop the spaces, as system paths do; the name shown keeps them.
- They are searched like any bundle in the local domain, so `open https://...`
  reaches NetSurf and a `.txt` reaches Mousepad. They get no desktop entry of
  their own -- the package's is there -- and Window Maker's menu lists them
  under **Linux**.

Kept current three ways: **schos-base's apk trigger** on
`/usr/share/applications` runs `lsregister -linux` whenever a package changes
it (so `apk add mousepad` makes `Mousepad.app`, `apk del` takes it away);
**`os.schos.lsregister`** does the same at every boot; and the image is built
with them already made. `lsregister -dump` lists every bundle with what it opens.

## The bundle API

For a program in a bundle to find itself and its resources -- macOS's
`NSBundle.mainBundle`, small. Found by walking up from `/proc/self/exe` to the
first `.app` folder with an `Info.plist`, or from `SCHOS_BUNDLE`.

| | C: `<schos/bundle.h>`, header-only | Finch: `import bundle` (`lib/finch`) |
|---|---|---|
| this program's bundle | `schos_bundle_path(out, cap)` | `bundle.main_bundle()` |
| a resource | `schos_bundle_resource(name, out, cap)` | `b.resource(name)` |
| an `Info.plist` value | `schos_bundle_info(key, ...)`, `schos_bundle_info_at(dir, key, ...)` | `b.str_key(key)`, or `b.info` whole |
| its libraries | `Contents/Frameworks`, linked `-Wl,-rpath,'$ORIGIN/../Frameworks'` | `b.frameworks()` |

The C header reads XML plists and string values; the Finch module reads all
three formats and everything in them. `/usr/lib/schos/tests/BundleDemo.app`
proves the arrangement on SchOS: it finds its bundle, a resource and its name,
and calls into `Contents/Frameworks/libgreet.so`, which only its `$ORIGIN`
rpath can find.

## Files

The file viewer that knows bundles (`app/Files`, `/System/Applications/Files.app`),
laid out as NeXT's File Viewer was:

- **the browser** is the main view: folders run left to right, and selecting a
  folder in one column opens its contents in the next. A file or an application
  selected at the end gets a preview column: its icon, kind, size and date.
  **Icons** (Ctrl+2) is the other view, of the deepest folder;
- the **Location** row has clickable path components and uses its ellipsis
  menu for ancestors that do not fit. Visible path components are also drop
  targets. A click on its empty space, or Ctrl+L, makes it a field to type a
  path in: `~` is the home folder, a path without `/` is relative to the
  window's folder, Tab completes the last part, Return goes there, and Escape
  or a click elsewhere puts the path back;
- **the shelf** across the top, NeXT's. **Places** first: Home and the XDG
  user folders that exist (Desktop, Documents, Downloads, Pictures, Music,
  Videos, from `~/.config/user-dirs.dirs`). After a divider, the things kept
  at hand. Drop something on it to keep it, or onto a folder on it to move it
  there. One click shows it in the browser, two open it. Tiles lie flush until
  the pointer is over one, when it rises into a key. The tile for the window's
  folder is lit in the accent. Use the arrows or the wheel to reach more
  items. Kept items are in
  `~/Library/Preferences/org.schos.Files.plist` (key `Shelf`); Applications
  is the only one until anything else is put there. Places cannot be removed;
  to move one, edit `user-dirs.dirs`;
- a bundle is one item with its own icon (PNG) and its display name, without
  `.app`; `/` shows the NeXT half only (`/System/Library/CoreServices/hidden`),
  and dotfiles are hidden, until Ctrl+H;
- double-click or Return opens: a folder becomes the deepest column, anything
  else goes through `open`.

What it does to files, nothing ever overwritten (a name that is taken becomes
"name 2", a duplicate "name copy"):

| | |
|---|---|
| New Folder | Ctrl+Shift+N, then named in place |
| Rename | F2; the name is selected without its extension |
| Duplicate | Ctrl+D |
| Copy, Cut, Paste | Ctrl+C / X / V, into the folder of the column with the keyboard. Between windows and other file managers through the X clipboard, as `text/uri-list` and GNOME's `x-special/gnome-copied-files` |
| Move | drag onto a folder, a column, the path or the shelf; Ctrl copies, and a drop on another disk copies. **Between windows** through XDND (version 5, both ways): out to another Files or any window that takes `text/uri-list`, and in from any that offers it |
| Open With | every application, those that claim the file first (`open --candidates`), the default marked |
| Move to Trash | Delete. The Trash is `~/.Trash`, made when first used; `~/.Trash/.putback/<name>` remembers where each item came from, for **Put Back**. Empty Trash asks twice |

Selection is by click, Ctrl+click and Shift+click, Ctrl+A, the arrows (Right
into a folder, Left out), or by typing a name. **Hold and select**: press on
empty space in either view and drag. A band follows the pointer, and what it
touches is selected as it moves, scrolling when it reaches an edge. Shift adds
to the selection; Ctrl toggles what the band touches. The wheel scrolls the
column under the pointer, or the active one when the pointer is past the last
column. The right button opens a menu of
the same actions, and so do the Menu key and Shift+F10, at the selection. On
an application it has **Show Contents**, which opens the bundle as the folder
it is (macOS's Show Package Contents); on a folder, **Open in New Window** and **Open in Terminal** (also on a
column's background, for the folder it shows -- Terminal starts its shell in a
folder it is given: `open -a Terminal dir`). Folders shown are watched with inotify, so a change made
anywhere appears at once.

**The inspector** (Ctrl+I, or Info) is one panel that follows the selection, as
NeXT's did: icon, name and kind; size (a folder's, or several items', counted
by a child process so the window stays live); where it is; modified and last
opened; owner and group; permissions as checkboxes, changeable by the owner;
and what opens it, asked of `open --which` so it is the answer `open` acts on.
For a bundle: its identifier, version and the document types it claims.

Files claims folders (`CFBundleTypeOSTypes` `fold`), so `open /some/folder`
opens it there, and `Files /some/file` shows the file selected. Everything it
draws is drawn by **IcyusKit** (below); it is its first user.

## Calculator

`app/Calculator`. The mathematics (`engine.c`, `units.c`) knows nothing of
windows, and `make calc-check` tests it on the build machine. The window
(`app.h`) is split by mode, and Ctrl+1 to Ctrl+5 switch modes.

| Mode | What it is for |
|---|---|
| **Standard** | The compact one: arithmetic, `%`, +/-, memory (MC MR M+ M-), parentheses |
| **Scientific** | Trigonometry and its inverses, hyperbolic functions, logarithms, powers, roots, factorials, constants (`pi e tau phi i`), scientific notation (EE), degrees or radians, and complex numbers when switched on |
| **Programmer** | Exact integers of 8, 16, 32 or 64 bits, signed or not. Hex, decimal, octal and binary at once, with clickable bits. C's operators and precedence: `& \| ^ ~ << >>`, plus `rol`, `ror` and `**`. `0x`, `0b`, `0o` and `0d` override the base |
| **Graphing** | Up to five functions of x. Drag to pan; the wheel or the buttons zoom about the pointer. Trace shows every curve at the pointer, and where curves cross is found and listed |
| **Units** | Length, mass, temperature, time, speed, pressure, energy, angle, and digital storage in both SI (kB, MB) and IEC (KiB, MiB) units. The value may be an expression |

Behaviour common to the modes:

- **Typing and results.** Expressions are typed or keyed in, and their value
  shows under them as they grow. `=` or Return keeps the result, and the
  result goes to the history.
  - An operator typed after a result carries on from it (`ans`); anything else
    starts a new calculation.
  - Precedence is the usual: `2+3*4` is 14, `-2^2` is -4, and `2^3^2` is 512.
    Writing things side by side multiplies: `2pi`, `3(1+2)`.
  - `a + b%` adds b percent of a.
  - An unclosed parenthesis is closed at the end.
- **Errors.** Errors are sentences that name what is wrong ("ln is undefined
  at 0", "'9' is not a octal digit", "A shift by 40 is not less than the
  32-bit word"), and the caret goes to the culprit. `0/0` gets its own
  sentence: "You goofball, you can't do that!". Any other division by zero is
  "Cannot divide by zero". In Programmer, a result that overflows the word
  wraps and says so.
- **Clipboard.** Ctrl+C copies the result (Programmer's with its base's
  prefix), Ctrl+Shift+C the expression, and Ctrl+V pastes.
- **Kept between runs.** The history (Ctrl+H, or *History* in the display) is
  in `$XDG_STATE_HOME/schos/calculator-history`. The mode, sizes, angle unit,
  word, functions and units are in `$XDG_CONFIG_HOME/schos/calculator.conf`.

## IcyusKit

The system's look as one library (`lib/IcyusKit`), so that applications drawing
through it follow the design when it changes, without being rebuilt. It is
[Icyus](../Website/icyus/README.md), the design system, drawn natively, and it
replaces NiveusKit (Icyus's predecessor; the API's `nk_` became `ik_`):

- **Tokens.** Icyus's dark appearance as named roles (`IK_CANVAS`, `IK_BODY`,
  `IK_ELEVATED`, `IK_INSET`, `IK_BORDER`, `IK_TEXT`, `IK_ACCENT`, ...): the
  sRGB Icyus's OKLCH formulas give for its brand colour `#80C0DF`.
- **Materials**, each following the CSS rule it names. A key is
  `.nv-button`: a sheen, a hairline border, the bevel (a lit top line, a
  shaded bottom one), the dark contact outline and elevation 2. It lifts a
  pixel under the pointer (`IK_HOVERED`) and sinks and squashes when pressed
  (`IK_PRESSED`). The ice primary (`IK_SELECTED`) has a strong sheen and a
  coloured glow. Wells have an inset shadow and the lit ledge. Cards, toolbars
  (Frost Ice), the selection (ice at a fifth, with an ice hairline), scroll
  thumbs, checkboxes, segmented controls, the focus ring and the elevation
  scale 1–5 are drawn the same way. Corners are crystal: 1–3 px.
- **Colours are not fixed.** Every token is read from the running theme
  (`ik_current_theme()`), derived at start-up from a brand colour by Icyus's
  OKLCH formulas, as the CSS derives it. The brand colour comes from
  `icyus/theme.conf`, looked up the XDG way: `$XDG_CONFIG_HOME` (normally
  `~/.config/icyus/theme.conf`), then each of `$XDG_CONFIG_DIRS`. The
  system's copy is `/etc/xdg/schos/icyus/theme.conf`:

  ```
  brand    = #80C0DF     # any colour; surfaces, text and accent follow it
  geometry = crystal     # or glacial: 10 px corners
  motion   = full        # or reduced
  ```

  `IK_BRAND=#rrggbb` in the environment overrides the file for one program.
  This is where a future Appearance panel writes. The console and the boot
  manager keep the default ice: they run before any user's file can be read.
- **Motion.** Icyus's durations (`IK_DURATION_FAST` 110 ms, `_NORMAL` 235,
  `_TRAVEL` 245, ...) and curves (`IK_EASE_STANDARD`, `_ENTRANCE`, `_SPRING`,
  `_EMPHASIZED`), as exact cubic Béziers. An `ik_anim` goes from where it is to
  a new value, continuing smoothly when interrupted. `ik_key_between()` draws
  a key part-way between two states, and the window loop paints at the
  display's pace while anything is moving. `IK_REDUCED_MOTION` in the
  environment, or `motion = reduced`, turns all of it off.
- **Controls with state.** `ik_control` carries a control's hover and press
  animations. `ik_control_key()` draws it part-way between rest, hover and
  pressed. `ik_segments_moving()` is a segmented switch whose marker travels
  to the chosen segment.
- Instrument Sans for Latin as well as ASCII, at 11, 13, 14 and 30 px
  (`IK_FONT_DISPLAY`, for a figure read at a glance), and JetBrains Mono
  (`IK_FONT_MONO`) where columns of digits must line up. The faces have no
  superscripts, micro sign or Greek, so labels say `x^2`, `um` and `pi`. PNG
  icons are scaled and kept, and there is a
  window to show it all in. Single-window utilities share an X11 event loop
  with optional periodic updates.

The applications use the motion as Icyus does:

- **Calculator:** the window reshapes itself between modes, and the new keys
  settle in row by row. Keys lift under the pointer and sink when pressed, by
  mouse or keyboard. A result glides into the display. The history slides up
  over the keypad. Programmer's base marker and every switch's marker travel.
- **Volumes:** the selection travels between rows, the meter settles, and the
  buttons respond.
- **System Monitor:** its figures count to new values, the history glides a
  column at a time, and its panels are cards.
- **Files:** menus unfold along their block axis, and a new column glides in
  from the direction of travel. Toolbar buttons rise and sink. The
  Columns/Icons marker travels, and the old view slides out under the new one.
  Shelf tiles rise under the pointer.

A framework in macOS's shape:

```
/System/Library/Frameworks/IcyusKit.framework/
    IcyusKit                  the library (soname "IcyusKit"); /usr/lib/libIcyusKit.so links here
    Headers/IcyusKit.h
    Resources/Info.plist
```

An application links it with that folder as its rpath. A window's canvas is
shared with the X server through MIT-SHM when it can be, so presenting a frame
is one short request -- 2 to 30 ms for a 960x560 window, where sending it through
the socket took 200 ms (and, before the socket was fixed, five seconds); over a
network it falls back to `XPutImage`. The boot manager keeps its own copy of the
same drawing, since it runs before anything can be loaded.

The X headers it builds against are Alpine's, pinned in `ports/alpine/dev.lock`
(`libx11-dev`, `xorgproto`, `libxext-dev`) and unpacked under `build/xdev` --
never into the image.

## What comes with SchOS

Each one is a folder in `app/` -- its `Info.plist`, `Resources/`, and
`Sources/` (C, or a script named after the application) -- and `make` puts the
completed bundles in `/System/Applications` (`app/README.md`):

| Bundle | Identifier | |
|---|---|---|
| `Terminal.app` | `org.schos.Terminal` | an xterm in your home; opens `.command`, `.sh` and `.tool` files by running them |
| `AboutThisMachine.app` | `org.schos.AboutThisMachine` | the mark, release, processor, memory and displays, in a window or on the terminal |
| `WPrefs.app` | `org.windowmaker.WPrefs` | Window Maker's preferences, which Alpine ships as a plain program |
| `Files.app` | `org.schos.Files` | the file viewer: columns, icons, the inspector; opens folders |
| `Calculator.app` | `org.schos.Calculator` | Standard, Scientific, Programmer, Graphing and Units ([below](#calculator)) |
| `SystemMonitor.app` | `org.schos.SystemMonitor` | live CPU and memory history, uptime, and pause/resume |
| `Volumes.app` | `org.schos.Volumes` | mounted filesystem capacity and available space, with a shortcut to open a mount in Files |

## Compatibility with macOS and GNUstep

The aim is bundles that work with macOS's and GNUstep's, not just look like
them. That comes in four levels, each worth having on its own:

| Level | What works | What it takes | State |
|---|---|---|---|
| **1. The format** | a `.app` from macOS or GNUstep is recognised, its `Info.plist` read, its icon shown | both layouts, XML and OpenStep plists, macOS's keys | built |
| **2. GNUstep applications** | GNUstep programs (the OpenStep API Cocoa grew from) run as native bundles | GNUstep base, GUI and back end, and `libobjc2` built with clang | open |
| **3. macOS command-line programs** | an x86-64 Mach-O binary from a Mac runs | a Mach-O loader and `dyld` in user space, Darwin's system calls as a third `syscall_map` ([syscalls.md](syscalls.md)), and `libSystem` -- Darling's route | later |
| **4. macOS applications** | a Cocoa `.app` from a Mac runs | AppKit and Apple's other closed frameworks; GNUstep is the nearest substitute | research |

Level 2 is ordinary porting with no kernel work in it, and the natural next
one. Level 3 reaches only Intel and universal binaries; ARM-only Mac programs
would need instruction translation as well.

### ELF, not Mach-O (decided 2026-11-18)

Mach-O was considered as the format of SchOS's own programs and dropped.
What makes SchOS NeXT-like is the bundle, the domains, `open` and Files --
nobody sees what is inside `Contents/MacOS/`. Two formats would mean two
loaders, two dynamic linkers and two builds of every library for programs
that would do what they do now. Running a Mac's programs (level 3) is
compatibility, like the Linux ABI, and waits until someone needs it.

Finch, not Objective-C, is the intended language for native applications;
today's applications are C drawn by [IcyusKit](#icyuskit).

## Testing

`make finch-test` runs the `test` blocks of `open`, `bundle` and `plist`:
all three plist formats, malformed ones, both bundle layouts, the domain order
and the editor-over-viewer rule. On SchOS: `ls /`, `open -W -a "about this
machine"`, `open -W /tmp/x.command`, `adduser -D someone && grep someone
/etc/passwd`, and `apk add` of anything.
