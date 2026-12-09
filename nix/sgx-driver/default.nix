# PowerVR SGX540 kernel driver (pvrsrvkm, IMG DDK 1.17.4948957) as an
# out-of-tree module. The source is Maemo Leste's in-tree port for the Droid 4
# (also OMAP4430 / SGX540 rev 120, kernel 6.18): drivers/gpu/drm/pvrsgx of
# their droid4-linux tree. pvr-drv.c binds to mainline's "ti,omap4430-gpu"
# node, so the device tree needs nothing new.
#
# The userspace side (sgx-ddk-um ti443x blobs, pvrsrvinit) must be the same
# DDK version: pvrsrvinit refuses a kernel driver built with other options.
{
  lib,
  stdenv,
  fetchgit,
  kernel,
}:

stdenv.mkDerivation {
  pname = "pvrsrvkm-omap4";
  version = "1.17.4948957";

  src = fetchgit {
    url = "https://git.maemo.org/leste-upstream-forks/droid4-linux.git";
    # tag maemo-kernel-6.18.51.2
    rev = "9be43277d1685e0ae41185ec102e93ed0b55e34b";
    sparseCheckout = [
      "drivers/gpu/drm/pvrsgx/Makefile"
      "drivers/gpu/drm/pvrsgx/pvr-drv.c"
      "drivers/gpu/drm/pvrsgx/pvr-drv.h"
      "drivers/gpu/drm/pvrsgx/1.17.4948957"
    ];
    hash = "sha256-BLCvt7W3yR8AlADAarHGmENa1HSwnHCLfH9LekZUTIA=";
  };

  sourceRoot = "droid4-linux-9be4327/drivers/gpu/drm/pvrsgx";

  # The top-level Makefile builds every OMAP4 variant; the Glass only has the
  # OMAP4430 one (SGX540 rev 120), so drop the OMAP4470 (SGX544) build.
  postPatch = ''
    sed -i '/MAKE    $(obj): omap4470/,+3d' Makefile
  '';

  nativeBuildInputs = kernel.moduleBuildDependencies;

  makeFlags = [
    "-C"
    "${kernel.dev}/lib/modules/${kernel.modDirVersion}/build"
    "M=$(PWD)"
    "ARCH=${stdenv.hostPlatform.linuxArch}"
    "CROSS_COMPILE=${stdenv.cc.targetPrefix}"
    # What the in-tree Kconfig would set (Maemo Leste omap2plus_defconfig).
    "CONFIG_SGX=y"
    "CONFIG_SGX_OMAP=m"
    "CONFIG_SGX_DRM=y"
    "CONFIG_PVRSGX_1_17_4948957=y"
  ];
  buildFlags = [ "modules" ];

  # No module signing: an empty certificate for nixpkgs' module aggregator, which expects one per external module.
  installPhase = ''
    runHook preInstall
    ko=$(find . -name 'pvrsrvkm_omap4_sgx540_120.ko')
    install -Dm444 "$ko" \
      $out/lib/modules/${kernel.modDirVersion}/extra/pvrsrvkm_omap4_sgx540_120.ko
    touch $out/lib/modules/${kernel.modDirVersion}/extra/pvrsrvkm_omap4_sgx540_120.ko.cer
    runHook postInstall
  '';

  meta.license = lib.licenses.gpl2Only;
}
