# Out-of-tree module for the Glass LCoS display (notle-display.c). Builds in
# about a minute against the kernel's -dev output and ships in the NixOS
# system, so driver changes deploy over ssh without reflashing the kernel.
{
  lib,
  stdenv,
  kernel,
}:

stdenv.mkDerivation {
  pname = "notle-display";
  version = "0.1";

  src = lib.fileset.toSource {
    root = ./.;
    fileset = ./notle-display.c;
  };

  nativeBuildInputs = kernel.moduleBuildDependencies;

  postUnpack = ''
    echo 'obj-m := notle-display.o' > $sourceRoot/Kbuild
  '';

  makeFlags = [
    "-C"
    "${kernel.dev}/lib/modules/${kernel.modDirVersion}/build"
    "M=$(PWD)"
    "ARCH=${stdenv.hostPlatform.linuxArch}"
    "CROSS_COMPILE=${stdenv.cc.targetPrefix}"
  ];
  buildFlags = [ "modules" ];

  # No module signing: an empty certificate for nixpkgs' module aggregator, which expects one per external module.
  installPhase = ''
    install -Dm444 notle-display.ko \
      $out/lib/modules/${kernel.modDirVersion}/extra/notle-display.ko
    touch $out/lib/modules/${kernel.modDirVersion}/extra/notle-display.ko.cer
  '';

  meta.license = lib.licenses.gpl2Only;
}
