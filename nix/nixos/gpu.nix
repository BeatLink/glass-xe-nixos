# PowerVR SGX540 3D acceleration, the Maemo Leste stack (Droid 4):
#   kernel:    pvrsrvkm_omap4_sgx540_120 (nix/sgx-driver), binds ti,omap4430-gpu
#   init:      pvrsrvinit loads the SGX microkernel once per boot
#   userspace: closed DDK 1.17 libraries (sgx-ddk-um) behind Mesa's gallium
#              sgx driver (EGL/GBM/GLES on omapdrm)
{ config, lib, pkgs, ... }:

let
  mesa-sgx = pkgs.callPackage ../sgx-userspace/mesa.nix { };
  sgx-ddk-um = pkgs.callPackage ../sgx-userspace/ddk-um.nix { inherit mesa-sgx; };

  # GLES2 spinning cube straight on KMS; the first test of the stack.
  kmscube = pkgs.kmscube.overrideAttrs {
    buildInputs = [
      pkgs.libdrm
      mesa-sgx
    ];
    mesonFlags = [ "-Dgstreamer=disabled" ];
  };
in
{
  boot.extraModulePackages = [
    (config.boot.kernelPackages.callPackage ../sgx-driver { })
  ];

  nixpkgs.config.allowUnfreePredicate =
    pkg: builtins.elem (lib.getName pkg) [ "sgx-ddk-um-ti443x" ];

  hardware.graphics = {
    enable = true;
    package = mesa-sgx;
    extraPackages = [ sgx-ddk-um ];
  };

  environment.systemPackages = [ kmscube ];

  systemd.services.pvrsrvinit = {
    description = "Load the PowerVR SGX microkernel";
    wantedBy = [ "multi-user.target" ];
    after = [ "systemd-modules-load.service" ];
    serviceConfig = {
      Type = "oneshot";
      RemainAfterExit = true;
      ExecStartPre = "${pkgs.kmod}/bin/modprobe pvrsrvkm_omap4_sgx540_120";
      ExecStart = "${sgx-ddk-um}/bin/pvrsrvinit";
    };
  };
}
