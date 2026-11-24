# libfuse 3.18, for statx: the version that lets a FUSE filesystem report a
# birth time. nixpkgs carries 3.17, whose low-level API has no statx
# operation, so `stat -c %W` on SchFS said 0 although every inode stores one.
{ fuse3, fetchzip }:

fuse3.overrideAttrs (old: rec {
  version = "3.18.2";
  src = fetchzip {
    url = "https://github.com/libfuse/libfuse/releases/download/fuse-${version}/fuse-${version}.tar.gz";
    sha256 = "0f8sxvq9dcqawgaf3cx8bkb0r2vhy350cbhbl4x6bb9lkbf20rwp";
  };
  # nixpkgs' patches are written against 3.17's tree.
  patches = [ ];
  # What one of those patches did: keep the udev rule inside the output.
  mesonFlags = (old.mesonFlags or [ ]) ++ [ "-Dudevrulesdir=${placeholder "out"}/etc/udev/rules.d" ];
})
