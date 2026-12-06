# The Glass LCoS display: omapdrm drives the video, the notle-display module
# (nix/display-driver) powers the panel and drives the LEDs as a backlight.
{ config, pkgs, ... }:

let
  glass-display = pkgs.writeShellApplication {
    name = "glass-display";
    runtimeInputs = [
      pkgs.coreutils
      pkgs.gawk
      config.systemd.package # systemctl suspend, systemd-inhibit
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

  # Automatic brightness from the LTR-506 light sensor, only once enabled with
  # `glass-display auto on` (the flag lives in /var/lib/glass-display).
  # Brightness is full otherwise.
  #
  # systemd-backlight would restore the last session's level over the driver's
  # full-brightness default, so it is masked for the display.
  systemd.services."systemd-backlight@backlight:notle-display".enable = false;
  systemd.services.glass-display-auto = {
    description = "Glass display brightness from the light sensor";
    wantedBy = [ "multi-user.target" ];
    after = [ "systemd-modules-load.service" ];
    unitConfig.ConditionPathExists = "/var/lib/glass-display/auto-brightness";
    serviceConfig = {
      ExecStart = "${glass-display}/bin/glass-display auto-loop";
      Restart = "on-failure";
      RestartSec = 5;
    };
  };

  # Blank after a minute without touchpad input or when the Glass is taken
  # off; a touch or putting it on brings it back. With glass.sleep.* set, the
  # same service suspends the Glass.
  systemd.services.glass-display-idle = {
    description = "Blank the Glass display (and suspend) when idle or not worn";
    environment = {
      GLASS_SLEEP_IDLE = toString config.glass.sleep.idle;
      GLASS_SLEEP_REMOVED = toString config.glass.sleep.whenRemoved;
    };
    wantedBy = [ "multi-user.target" ];
    after = [ "systemd-modules-load.service" ];
    serviceConfig = {
      ExecStart = "${glass-display}/bin/glass-display idle 60";
      Restart = "on-failure";
      RestartSec = 5;
    };
  };
}
