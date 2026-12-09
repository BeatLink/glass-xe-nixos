# Camera: the OMAP4 imaging subsystem driver (omap4iss, last in mainline
# staging in v6.12, ported to 6.18 with device tree probing and v4l2-async)
# and the OV5680 sensor driver. Out of tree like nix/display-driver; needs the
# media options in nix/kernel/glass.config.
{
  lib,
  stdenv,
  kernel,
}:

stdenv.mkDerivation {
  pname = "glass-camera-drivers";
  version = "0.1";

  src = lib.fileset.toSource {
    root = ./.;
    fileset = lib.fileset.unions [
      ./Kbuild
      (lib.fileset.fileFilter (f: f.hasExt "c" || f.hasExt "h") ./.)
    ];
  };

  nativeBuildInputs = kernel.moduleBuildDependencies;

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
    for m in omap4-iss ov5680; do
      install -Dm444 $m.ko $out/lib/modules/${kernel.modDirVersion}/extra/$m.ko
      touch $out/lib/modules/${kernel.modDirVersion}/extra/$m.ko.cer
    done
  '';

  meta.license = lib.licenses.gpl2Only;
}
