# app/ -- the applications that come with SchOS

Each folder is one application bundle, installed as
`/System/Applications/<Name>.app`. The folder is found by its `Info.plist`, so
adding an application is adding a folder; nothing is listed in a Makefile.

```
app/<Name>/
  Info.plist            -> Contents/Info.plist
  Resources/            -> Contents/Resources/   icons (tools/python/mkicons.py), images
  Sources/*.c           -> Contents/MacOS/<Name>  compiled and linked with IcyusKit and libX11
  Sources/<Name>.sh     -> Contents/MacOS/<Name>  or: the program is this script
  Tests/                host tests, run on the build machine
  app.mk                optional: rules only this application needs (Calculator's calc-check)
```

| Application | Program | |
|---|---|---|
| `Files` | C | the file viewer (docs/architecture/bundles.md) |
| `Calculator` | C | five modes; `make calc-check` tests the engine |
| `SystemMonitor` | C | CPU and memory over the last minute |
| `Volumes` | C | mounted volumes and their free space |
| `Terminal` | script | xterm in Icyus Dark |
| `AboutThisMachine` | script | fastfetch and the release |
| `WPrefs` | script | Window Maker's preferences |

- `make apps` builds the compiled ones into `build/app/<Name>/<Name>`.
- `make` (through `apps-install`, packaging/install.mk) assembles the bundles.
- Command-line programs stay in `cmd/`; a program belongs here when it is
  something you open from Applications.
