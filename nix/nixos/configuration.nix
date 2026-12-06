# The standalone image: a stripped-down NixOS for Google Glass Explorer
# Edition, and a demo of the flake's modules: the hardware layer
# (nixosModules.default), the base (nixosModules.base, how NixOS boots and
# where it lives on the eMMC), the USB gadget, the Wi-Fi client and the
# showcase app.
#
# No Nix daemon on the device: systems are built on the host and copied over
# (scripts/deploy.sh).
{
  lib,
  pkgs,
  modulesPath,
  ...
}:

{
  imports = [
    "${modulesPath}/profiles/minimal.nix"
    ../base
    ./usb-gadget.nix
    ./network.nix
    ./showcase.nix
  ];

  boot.kernelParams = [
    "printk.devkmsg=on"
    # An oops reboots instead of leaving a half-working system.
    "oops=panic"
    "panic=10"
  ];

  # Stock Android's system (p8) and cache (p9) partitions, once reformatted
  # for NixOS (README, "Running without Android"). Skipped while the labels
  # are absent, so a Glass that keeps Android, or has them merged into
  # userdata (scripts/repartition.py), is unaffected. eMMC partitions are
  # there from the first moment of boot, so a short device timeout: the
  # default 90 s held boot at swap.target on a merged Glass.
  fileSystems."/srv" = {
    device = "/dev/disk/by-label/glass-extra";
    fsType = "ext4";
    options = [
      "noatime"
      "nofail"
      "x-systemd.device-timeout=5s"
    ];
  };
  swapDevices = [
    {
      device = "/dev/disk/by-label/glass-swap";
      priority = 1;
      options = [
        "nofail"
        "x-systemd.device-timeout=5s"
      ];
    }
  ];

  zramSwap = {
    enable = true;
    memoryPercent = 50;
    # The kernel has lzo/lzo-rle only (no zstd in omap2plus_defconfig).
    algorithm = "lzo-rle";
  };

  # No DNS on the USB link; resolved only slowed the boot.
  services.resolved.enable = false;

  # --- Stripped down ---
  nix.enable = false;
  documentation.enable = false;
  documentation.man.enable = false;
  documentation.nixos.enable = false;
  programs.command-not-found.enable = false;
  environment.defaultPackages = [ ];
  fonts.fontconfig.enable = false;
  security.polkit.enable = false;
  services.udisks2.enable = false;
  services.lvm.enable = false;
  boot.enableContainers = false;
  system.disableInstallerTools = true;
  xdg.mime.enable = false;
  xdg.icons.enable = false;
  xdg.sounds.enable = false;
  xdg.autostart.enable = false;
  hardware.enableRedistributableFirmware = false;
  services.timesyncd.enable = false; # no network beyond USB yet
  systemd.coredump.enable = false;
  services.journald.extraConfig = ''
    SystemMaxUse=32M
    RuntimeMaxUse=8M
  '';

  environment.systemPackages = with pkgs; [
    spi-tools # iCE40 FPGA registers via /dev/spidev0.0 (display bring-up)
    i2c-tools
    usbutils
    evtest
    zstd # scripts/deploy.sh ssh unpacks closures with it
  ];

  # Where the Glass goes after a reboot: the kernel writes the reboot command
  # for the bootloader (nix/kernel/glass-reboot-reason.patch):
  #   reboot                                     -> boot partition
  #   systemctl reboot --reboot-argument=recovery -> this NixOS (recovery)
  #   systemctl reboot --reboot-argument=bootloader -> fastboot
  # A crash or watchdog reset also boots the boot partition.

  # The power button is on the inside of the battery housing, awkward to reach
  # while wearing the Glass: a press shuts down cleanly (the touchpad wakes the
  # display). Holding it for several seconds is the PMIC's hard power-off.
  services.logind.settings.Login.HandlePowerKey = "poweroff";

  # Suspend after 5 minutes without input and 10 s after the Glass is taken
  # off (glass-display sleep-after changes the first at runtime). A touch or
  # putting the Glass on wakes it; a power press while asleep wakes it and
  # then shuts down.
  glass.sleep = {
    idle = 300;
    whenRemoved = 10;
  };

  # Battery drain while awake and per suspend: `glass-battery-log report`.
  glass.batteryLog.enable = true;

  # /var is on /data, so keep the journal across boots.
  services.journald.storage = "persistent";

  # --- Network: USB link in usb-gadget.nix, Wi-Fi client in network.nix ---
  networking.hostName = "glass";
  networking.useDHCP = false;
  networking.useNetworkd = true;

  services.openssh = {
    enable = true;
    settings = {
      PasswordAuthentication = false;
      KbdInteractiveAuthentication = false;
      PermitRootLogin = "prohibit-password";
    };
    # Host keys persist on /var (bind of /data/nixos/var).
    hostKeys = [
      {
        path = "/var/lib/ssh/ssh_host_ed25519_key";
        type = "ed25519";
      }
    ];
  };
  # Every keys/*.pub in the checkout (git add it; flakes only see tracked files).
  users.users.root.openssh.authorizedKeys.keyFiles =
    let
      dir = ../../keys;
    in
    map (f: dir + "/${f}") (
      builtins.filter (lib.hasSuffix ".pub") (builtins.attrNames (builtins.readDir dir))
    );

  time.timeZone = "UTC";
  i18n.defaultLocale = "C.UTF-8";
  i18n.supportedLocales = [ "C.UTF-8/UTF-8" ];

  system.stateVersion = "26.05";
}
