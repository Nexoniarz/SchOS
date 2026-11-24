# SchFS for Linux, as a Nix package: schfs (the FUSE driver, under the name a
# mount helper looks for), mkfs.schfs, schfs_fsck, and mount.fuse.schfs so that
# `mount -t fuse.schfs DEV DIR` works.
{ lib, stdenv, fuse3, pkg-config, runtimeShell, util-linux }:

let
  root = ../../..;
  keep = [ "lib" "lib/schfs" "include" "tools"
           "tools/schfs_fsck.c" "tools/schfs_repair.c" "cmd" "cmd/schfs" "cmd/schfs/main.c" "projects" "projects/schfs-linux" ];
in
stdenv.mkDerivation {
  pname = "schfs-linux";
  version = "2";
  src = lib.cleanSourceWith {
    src = root;
    filter = path: type:
      let rel = lib.removePrefix (toString root + "/") (toString path); in
      builtins.elem rel keep
      || lib.hasPrefix "lib/schfs/" rel
      || lib.hasPrefix "include/" rel
      || (lib.hasPrefix "projects/schfs-linux/" rel && !(lib.hasPrefix "projects/schfs-linux/test/" rel));
  };
  nativeBuildInputs = [ pkg-config ];
  buildInputs = [ fuse3 ];
  # -B: the source filter takes projects/schfs-linux whole, and binaries built
  # there by hand (against whatever libfuse that shell had) would otherwise
  # look up to date and be installed as they are.
  buildPhase = "make -B -C projects/schfs-linux";
  installPhase = ''
    mkdir -p $out/bin
    install -m755 projects/schfs-linux/schfs-fuse $out/bin/schfs
    install -m755 projects/schfs-linux/mkfs.schfs $out/bin/mkfs.schfs
    install -m755 projects/schfs-linux/schfs_fsck $out/bin/schfs_fsck
    install -m755 projects/schfs-linux/schfs $out/bin/schfsctl
    # The helper `mount -t fuse.schfs DEV DIR -o OPTS` runs. It starts the
    # driver by its absolute path itself rather than going through mount.fuse3,
    # which looks the driver up by name in whatever PATH mount hands it -- and
    # on NixOS that found nothing, so every mount, xfstests' included, failed
    # with "schfs: command not found". mount's own flags (-n, -v, -s) are not
    # the driver's and are dropped; -o is passed on.
    cat > $out/bin/mount.fuse.schfs <<EOF
    #!${runtimeShell}
    dev=\$1 dir=\$2
    shift 2
    opts=
    while [ \$# -gt 0 ]; do
        case \$1 in
        -o) opts=\$2; shift 2 ;;
        -o*) opts=\''${1#-o}; shift ;;
        *) shift ;;
        esac
    done
    # A remount is the kernel's business: the daemon is already running,
    # and starting a second on the same device only fails with EBUSY.
    case ",\$opts," in
    *,remount,*)
        # FUSE takes no options of its own at a remount ("No changes allowed
        # in reconfigure"), so only read-only or read-write goes through.
        ro=rw
        case ",\$opts," in *,ro,*) ro=ro ;; esac
        exec ${util-linux}/bin/mount -i --options-mode ignore --options-source disable -o "remount,\$ro" "\$dir" ;;
    esac
    exec $out/bin/schfs "\$dev" "\$dir" \''${opts:+-o "\$opts"}
    EOF
    chmod 755 $out/bin/mount.fuse.schfs
  '';
}
