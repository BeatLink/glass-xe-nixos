# The Glass boots into glass-showcase on its display instead of a login
# prompt: one card per hardware feature, each showing it live and testing it
# (swipe between cards, tap for a card's actions). A shell is still one ssh
# away; `systemctl stop glass-showcase` gives the console back.
{ lib, pkgs, ... }:

let
  showcase = pkgs.callPackage ../showcase { };
  waitForDisplay = pkgs.writeShellScript "wait-for-fb0" ''
    for _ in $(${pkgs.coreutils}/bin/seq 1 150); do
      [ -e /dev/fb0 ] && exit 0
      ${pkgs.coreutils}/bin/sleep 0.2
    done
    exit 1
  '';
in
{
  environment.systemPackages = [ showcase ];

  # The app owns tty1 (it switches it to graphics mode, so fbcon stays off it).
  systemd.services."getty@tty1".enable = false;
  systemd.services."autovt@tty1".enable = false;

  systemd.services.glass-showcase = {
    description = "Glass hardware showcase on the display";
    wantedBy = [ "multi-user.target" ];
    after = [ "systemd-modules-load.service" "glass-audio-defaults.service" ];
    conflicts = [ "getty@tty1.service" ];
    # Commands the cards run: aplay/arecord, iw, bluetoothctl, kmscube, systemctl.
    environment.PATH = lib.mkForce "/run/wrappers/bin:/run/current-system/sw/bin";
    serviceConfig = {
      ExecStartPre = waitForDisplay;
      ExecStart = lib.getExe showcase;
      Restart = "always";
      RestartSec = 2;
      TTYPath = "/dev/tty1";
    };
  };
}
