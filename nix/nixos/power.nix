# Idle power. ondemand's default 20 ms sampling ran its work ~35 times a
# second, and every frequency change sends an IPI to retune the other core's
# local timer; 100 ms keeps it responsive with a fraction of the wakeups.
{ ... }:

{
  systemd.tmpfiles.rules = [
    "w /sys/devices/system/cpu/cpufreq/ondemand/sampling_rate - - - - 100000"
  ];
}
