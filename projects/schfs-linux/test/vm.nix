# The comparison, in a NixOS VM with root: ext4, btrfs, XFS and SchFS on
# identical virtual disks, the same tests on each.
#
#   nix-build projects/schfs-linux/test/vm.nix
#   cat result/report.md
#
# XFSTESTS=0 in the environment skips xfstests (it is most of the run time);
# ONLY=schfs runs SchFS alone.
{ pkgs ? import <nixpkgs> {} }:

let
  # libfuse 3.18 for statx, which is how a birth time reaches Linux.
  fuse3 = pkgs.callPackage ./fuse3.nix {};
  schfs = pkgs.callPackage ./package.nix { inherit fuse3; };
  # xfstests cannot make a FUSE filesystem afresh: for FSTYP=fuse its mkfs
  # steps do nothing, so the first test that wrecks the scratch device fails
  # every scratch test after it -- 86 of 180 failures in the first full run.
  # This runs mkfs$FUSE_SUBTYP (mkfs.schfs) where it exists.
  xfstests = pkgs.xfstests.overrideAttrs (old: {
    postFixup = (old.postFixup or "") + "\n" + ''
      chmod u+w $out/lib/xfstests/common/rc
      patch -d $out/lib/xfstests -p1 < ${./xfstests-fuse-mkfs.patch}
    '';
  });
  runXfstests = builtins.getEnv "XFSTESTS" != "0";
  # ONLY="schfs" runs one filesystem instead of all four.
  only = builtins.getEnv "ONLY";
  # XT_ONLY=1 runs xfstests and nothing else.
  xtOnly = builtins.getEnv "XT_ONLY" != "";
  # XT_TESTS="generic/001 generic/002": those tests instead of generic/quick.
  xtTests = builtins.getEnv "XT_TESTS";
  # XT_TIMEOUT=SECONDS caps the xfstests run (default four hours).
  xtTimeout = let t = builtins.getEnv "XT_TIMEOUT"; in if t == "" then "14400" else t;
in
pkgs.testers.runNixOSTest {
  name = "schfs-compare";
  # Four filesystems through xfstests take hours; the driver's default is one.
  globalTimeout = 10 * 3600;
  nodes.machine = { pkgs, ... }: {
    virtualisation = {
      memorySize = 4096;
      cores = 4;
      # Four for the side-by-side tests, two for xfstests (test, scratch).
      emptyDiskImages = [ 8192 8192 8192 8192 8192 8192 ];
      diskSize = 8192;
    };
    boot.supportedFilesystems = [ "ext4" "btrfs" "xfs" ];
    boot.kernelModules = [ "fuse" ];
    programs.fuse.userAllowOther = true;
    environment.systemPackages = with pkgs; [
      schfs fuse3 xfstests e2fsprogs btrfs-progs xfsprogs fio attr acl
      python3 xxd coreutils util-linux psmisc procps gnused gawk bc which
    ];
    # xfstests wants these users and groups, and a place to run.
    users.users.fsgqa = { isNormalUser = true; group = "fsgqa"; };
    users.users."123456-fsgqa" = { isNormalUser = true; group = "fsgqa"; };
    users.users.fsgqa2 = { isNormalUser = true; group = "fsgqa"; };
    users.groups.fsgqa = {};
    environment.etc."xfstests-exclude".text = "";
  };

  testScript = ''
    machine.wait_for_unit("multi-user.target")
    machine.succeed("mkdir -p /tmp/out /tmp/dataset")
    # A dataset everyone copies: a real tree of programs, libraries and text.
    machine.succeed("cp -rL ${pkgs.coreutils} /tmp/dataset/coreutils && cp -rL ${pkgs.python3}/lib/python3* /tmp/dataset/ && chmod -R u+w /tmp/dataset")
    # util-linux finds mount helpers in /sbin.
    # mount runs its helpers with a PATH of its own, and mount.fuse3 then runs
    # the driver by its subtype's name -- so both must be where that PATH looks.
    # Without the second, every xfstests mount failed with "schfs: command not
    # found" and the run reported nothing at all.
    machine.succeed("mkdir -p /sbin /bin && ln -sf ${schfs}/bin/mount.fuse.schfs /sbin/mount.fuse.schfs && ln -sf ${schfs}/bin/schfs /sbin/schfs && ln -sf ${schfs}/bin/schfs /bin/schfs")
    # What xfstests does to mount, done once by hand first, so a mount that
    # cannot work fails here in a minute instead of quietly emptying a report.
    machine.succeed("mkfs.schfs /dev/vdf >&2 && mkdir -p /mnt/probe && mount -v -t fuse.schfs -o allow_other /dev/vdf /mnt/probe >&2 && touch /mnt/probe/x && umount /mnt/probe")
    machine.succeed(
      "cd /tmp && "
      + "DATASET=/tmp/dataset XFSTESTS=${xfstests}/lib/xfstests XFSTESTS_TIMEOUT=${xtTimeout} "
      + "${if runXfstests then "" else "NO_XFSTESTS=1 "}"
      + "${if only == "" then "" else "ONLY='${only}' "}"
      + "${if xtOnly then "XT_ONLY=1 " else ""}"
      + "${if xtTests == "" then "" else "XT_TESTS='${xtTests}' "}"
      + "${let st = builtins.getEnv "XT_STACKS"; in if st == "" then "" else "XT_STACKS=${st} "}"
      + "XT_DEVS='/dev/vdf /dev/vdg' "
      + "bash ${./compare.sh} /tmp/out /dev/vdb /dev/vdc /dev/vdd /dev/vde >&2",
      timeout=9 * 3600,
    )
    machine.copy_from_vm("/tmp/out", "")
  '';
}
