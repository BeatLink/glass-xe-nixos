# Out-of-tree modules for Glass parts mainline does not cover: the TWL6030
# power button, the LTR-506 light/proximity sensor and the glasshub (worn
# detection, wink), plus the kernel's own DMIC codec. Same build as
# nix/display-driver, so they deploy over ssh without reflashing.
{
  lib,
  stdenv,
  kernel,
}:

stdenv.mkDerivation {
  pname = "glass-extra-drivers";
  version = "0.1";

  src = lib.fileset.toSource {
    root = ./.;
    fileset = lib.fileset.unions [
      ./twl6030-pwrbutton.c
      ./ltr506.c
      ./glasshub.c
    ];
  };

  nativeBuildInputs = kernel.moduleBuildDependencies;

  # Also the kernel's generic DMIC codec (sound/soc/codecs/dmic.c), which the
  # TI sound card needs for the microphone but glass.config does not build;
  # built here from the same kernel source so the image need not change.
  postUnpack = ''
    if [ -d ${kernel.src} ]; then
      cp ${kernel.src}/sound/soc/codecs/dmic.c $sourceRoot/
    else
      tar -xf ${kernel.src} -C $sourceRoot --strip-components=4 --wildcards '*/sound/soc/codecs/dmic.c'
    fi
    cat > $sourceRoot/Kbuild <<'EOF'
    obj-m := twl6030-pwrbutton.o ltr506.o glasshub.o snd-soc-dmic.o
    snd-soc-dmic-y := dmic.o
    EOF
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
    for m in twl6030-pwrbutton ltr506 glasshub snd-soc-dmic; do
      install -Dm444 $m.ko $out/lib/modules/${kernel.modDirVersion}/extra/$m.ko
      touch $out/lib/modules/${kernel.modDirVersion}/extra/$m.ko.cer
    done
  '';

  meta.license = lib.licenses.gpl2Only;
}
