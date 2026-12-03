# The Glass LCoS display: omapdrm drives the video, the notle-display module
# (nix/display-driver) powers the panel and drives the LEDs as a backlight.
{ config, pkgs, ... }:

let
  glass-display = pkgs.writeShellApplication {
    name = "glass-display";
    runtimeInputs = with pkgs; [
      coreutils
      gawk
    ];
    text = builtins.readFile ./glass-display.sh;
  };
in
{
  boot.extraModulePackages = [
    (config.boot.kernelPackages.callPackage ../display-driver { })
  ];

  environment.systemPackages = [ glass-display ];

  # 640x360: the 8x8 default gives 80x45 characters, too small to read in the
  # prism; Terminus 16x32 bold gives 40x11.
  console = {
    font = "ter-v32b";
    packages = [ pkgs.terminus_font ];
  };

  boot.kernelParams = [
    # The idle service below blanks the display; keep fbcon from doing its own.
    "consoleblank=0"
  ];

  # Blank after a minute without touchpad input; a touch brings it back.
  systemd.services.glass-display-idle = {
    description = "Blank the Glass display when the touchpad is idle";
    wantedBy = [ "multi-user.target" ];
    after = [ "systemd-modules-load.service" ];
    serviceConfig = {
      ExecStart = "${glass-display}/bin/glass-display idle 60";
      Restart = "on-failure";
      RestartSec = 5;
    };
  };
}
