# Battery drain log: a sample every minute while awake, and the gauge's charge
# before and after every suspend (duration, charge used, wake IRQ). Read it
# with `glass-battery-log report`; raw CSVs in /var/lib/glass-battery.
{ config, lib, pkgs, ... }:

let
  glass-battery-log = pkgs.writeShellApplication {
    name = "glass-battery-log";
    runtimeInputs = [
      pkgs.coreutils
      pkgs.gawk
      pkgs.gnused
    ];
    text = builtins.readFile ./glass-battery-log.sh;
  };
in
{
  options.glass.batteryLog.enable = lib.mkEnableOption ''
    the battery drain log (glass-battery-log): awake samples every minute and
    the charge used by each suspend
  '';

  config = lib.mkIf config.glass.batteryLog.enable {
    environment.systemPackages = [ glass-battery-log ];

    systemd.services.glass-battery-log = {
      description = "Log battery drain while awake";
      wantedBy = [ "multi-user.target" ];
      serviceConfig = {
        ExecStart = "${glass-battery-log}/bin/glass-battery-log sample-loop 60";
        Restart = "on-failure";
        RestartSec = 30;
      };
    };

    # Started on the way into sleep.target and stopped when the system comes
    # back out of it, so ExecStop runs after resume.
    systemd.services.glass-battery-sleep = {
      description = "Log the battery charge used by each suspend";
      wantedBy = [ "sleep.target" ];
      before = [ "sleep.target" ];
      unitConfig.StopWhenUnneeded = true;
      serviceConfig = {
        Type = "oneshot";
        RemainAfterExit = true;
        ExecStart = "${glass-battery-log}/bin/glass-battery-log pre-sleep";
        ExecStop = "${glass-battery-log}/bin/glass-battery-log post-sleep";
      };
    };
  };
}
