# -----------------------------------------------------------------------
# First-party userland
#
#   lib/   startup glue + syscall stubs every cmd/ program links against
#   cmd/   one directory per program: cmd/<name>/main.c -> $(SYSROOT)/bin/<name>
#
# To add a program: mkdir cmd/foo, write cmd/foo/main.c, add "foo" to CMDS below.
# Third-party software does NOT go here — see ports/.
# -----------------------------------------------------------------------
ULIB    = $(addprefix $(BUILD)/lib/, start.o glue.o usys.o)
CMDS    = schinit schinitd fbinfo shmtest socktest inputtest nettest reflink schattr ping chvt loadkeys sigtest memfdtest pcitest vgpud schdbg schdbgd resolvconf httpd schmode netecho ldlsd tone hwreport dynhello evtest xready locktest su passwd abitest usbtest open lsregister schfs schinst mkschfs sip shutdown zzz powerd acttest
CMDBINS = $(addprefix $(BUILD)/cmd/, $(CMDS))

# -----------------------------------------------------------------------
# Finch programs: cmd/<name>/main.fch -> $(SYSROOT)/bin/<name>
#
# Finch is the author's own language (docs/architecture/finch.md). A program
# in it is an ordinary static musl program: the compiler emits LLVM IR, clang
# compiles it with Finch's runtime, and the link is against the same musl the
# C programs above use -- so nothing on SchOS knows or cares which language a
# program was written in.
#
# To move a program to Finch: write cmd/foo/main.fch, delete cmd/foo/main.c,
# and add "foo" to FINCH_CMDS (it stays in CMDS). Other .fch files in
# cmd/foo/ are its modules and are dependencies too.
#
# The compiler is not vendored. FINCH_SRC is a checkout of the Finch
# repository; `make finch` bootstraps it there from its committed seed (three
# stages, the last two checked byte-identical). Set FINCH to use a finch that
# is already built somewhere else.
#
# FINCH_TARGET is musl, not glibc: `--target linux` would link the host's
# libc and the program would not start on SchOS. -nostdlibinc rather than
# -nostdinc keeps clang's own headers (cpuid.h, stdarg.h) and drops the
# host's, so Finch's C importer reads musl's <netinet/in.h>, not glibc's.
# -----------------------------------------------------------------------
FINCH_CMDS   = httpd open lsregister

# C programs written against POSIX rather than lib/, linked statically with
# musl, because the same source also builds for Linux: `schfs` manages a SchFS
# volume on either system (projects/schfs-linux builds it there).
MUSL_CMDS    = schfs schinst shutdown zzz powerd acttest
FINCH_SRC   ?= $(abspath ../Projects/Finch_IDE/Finch-main)
FINCH       ?= $(FINCH_SRC)/build/finch
FINCH_TARGET = x86_64-unknown-linux-musl
# SchOS's own Finch modules, importable by any Finch program here: the plist
# reader and the bundle API (docs/architecture/bundles.md).
FINCH_PATH   = $(CURDIR)/lib/finch
FINCH_LIB    = $(wildcard lib/finch/*.fch)
FINCH_CC     = clang --target=$(FINCH_TARGET) -fuse-ld=lld --sysroot=$(MUSLPREFIX) \
               -nostdlibinc -isystem $(MUSLPREFIX)/include -static

XDEV       = $(BUILD)/xdev
XDEV_STAMP = $(XDEV)/stamp
IKIT     = $(BUILD)/IcyusKit.framework
IKIT_LIB = $(IKIT)/IcyusKit
IKIT_DIR = /System/Library/Frameworks/IcyusKit.framework
BUNDLEDEMO = $(BUILD)/BundleDemo.app/Contents

# Local projects and dynamically linked musl programs.
PROJECTS ?=
DYNCC    = $(PORTCC) -O2 -D__SCHOS__ -I$(MUSLPREFIX)/include -fno-stack-protector
DYNLD    = -Wl,-dynamic-linker,/lib/ld-musl-x86_64.so.1 -Wl,-rpath,/lib
