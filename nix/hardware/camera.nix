# Camera: OV5680 on CSI2A through the OMAP4 ISS (nix/iss-driver). The device
# tree describes the sensor (I2C2, XCLK from FREF_CLK1, reset on gpio_100) and
# the ISS; the modules bind to it. Capture with media-ctl/v4l2-ctl or libcamera.
#
# Work in progress and off by default: the sensor and the CSI-2 link work, but
# the ISS stops writing to memory early in the first frame (docs/roadmap.md).
{ config, lib, pkgs, ... }:

{
  options.glass.camera.enable = lib.mkEnableOption ''
    the OMAP4 ISS and OV5680 camera drivers (work in progress: no frames yet)
  '';

  config = lib.mkIf config.glass.camera.enable {
    boot.extraModulePackages = [
      (config.boot.kernelPackages.callPackage ../iss-driver { })
    ];

    # media-ctl, v4l2-ctl; no Qt GUI or BPF IR decoders on the Glass.
    environment.systemPackages = [
      (pkgs.v4l-utils.override {
        withGUI = false;
        withBPF = false;
      })
    ];
  };
}
