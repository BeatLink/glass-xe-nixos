# The standalone image: a stripped-down NixOS for Google Glass Explorer
# Edition on top of the hardware layer (nix/hardware, nixosModules.default).
#
# Boot chain: stock bootloader -> boot.img (mainline zImage+DTB, our busybox
# stage 1 from nix/initramfs) -> switch_root into this system's stage 2.
# NixOS's own initrd is disabled; stage 1 assembles the root described in
# fileSystems below before handing over.
#
# No Nix daemon on the device: systems are built on the host and copied over
# (scripts/deploy.sh).
{
  config,
  lib,
  pkgs,
  modulesPath,
  ...
}:

{
  imports = [
    "${modulesPath}/profiles/minimal.nix"
    ./network.nix
    ./showcase.nix
  ];

  # --- Boot: stage 1 is built into the kernel (glass.initramfs) ---
  boot.initrd.enable = false;
  boot.loader.grub.enable = false;
  boot.loader.generic-extlinux-compatible.enable = false;
  # Kernel and DTB live in boot.img, not in /boot.
  boot.loader.initScript.enable = false;

  boot.kernelParams = [
    "printk.devkmsg=on"
    # An oops reboots instead of leaving a half-working system.
    "oops=panic"
    "panic=10"
  ];

  # --- Filesystems (mounted by stage 1; listed so systemd knows about them) ---
  fileSystems = {
    "/" = {
      device = "none";
      fsType = "tmpfs";
      options = [
        "mode=0755"
        "size=64m"
      ];
    };
    "/data" = {
      device = "/dev/mmcblk0p10";
      fsType = "ext4";
      options = [ "noatime" ];
    };
    "/nix" = {
      device = "/data/nixos/nix";
      fsType = "none";
      options = [ "bind" ];
    };
    "/var" = {
      device = "/data/nixos/var";
      fsType = "none";
      options = [ "bind" ];
    };
    "/home" = {
      device = "/data/nixos/home";
      fsType = "none";
      options = [ "bind" ];
    };
    "/root" = {
      device = "/data/nixos/root";
      fsType = "none";
      options = [ "bind" ];
    };
  };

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

  # The HS OMAP4430's RNG belongs to the secure world, so the kernel's CRNG
  # takes ~100 s of jitter entropy to initialise. Credit the seed saved on
  # /var (persistent on /data) so later boots do not wait for it. "force":
  # with a tmpfs root /etc/machine-id is new on every boot, so systemd sees
  # each boot as a first boot and "1" never credits (random-seed-tool.c).
  systemd.services.systemd-random-seed.environment.SYSTEMD_RANDOM_SEED_CREDIT = "force";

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

  # --- USB gadget: NCM networking + ACM serial console ---
  systemd.services.usb-gadget = {
    description = "USB gadget (NCM + ACM)";
    wantedBy = [ "sysinit.target" ];
    after = [ "sys-kernel-config.mount" ];
    requires = [ "sys-kernel-config.mount" ];
    before = [
      "network-pre.target"
      "serial-getty@ttyGS0.service"
    ];
    unitConfig.DefaultDependencies = false;
    serviceConfig = {
      Type = "oneshot";
      RemainAfterExit = true;
    };
    path = [ pkgs.coreutils ];
    script = ''
      g=/sys/kernel/config/usb_gadget/glass
      [ -e $g/UDC ] && [ -n "$(cat $g/UDC)" ] && exit 0
      for i in $(seq 1 50); do
        udc=$(ls /sys/class/udc 2>/dev/null | head -n 1)
        [ -n "$udc" ] && break
        sleep 0.2
      done
      [ -n "$udc" ] || { echo "no UDC"; exit 1; }
      mkdir -p $g/strings/0x409 $g/configs/c.1/strings/0x409 $g/functions/ncm.usb0 $g/functions/acm.GS0
      echo 0x1d6b > $g/idVendor
      echo 0x0104 > $g/idProduct
      echo 0x0200 > $g/bcdUSB
      echo "Google Glass (NixOS)" > $g/strings/0x409/product
      echo "notle" > $g/strings/0x409/manufacturer
      echo "${config.networking.hostName}" > $g/strings/0x409/serialnumber
      echo "NCM + ACM" > $g/configs/c.1/strings/0x409/configuration
      echo 250 > $g/configs/c.1/MaxPower
      echo 02:00:00:47:4c:01 > $g/functions/ncm.usb0/host_addr
      echo 02:00:00:47:4c:02 > $g/functions/ncm.usb0/dev_addr
      ln -sf $g/functions/ncm.usb0 $g/configs/c.1/
      ln -sf $g/functions/acm.GS0 $g/configs/c.1/
      echo "$udc" > $g/UDC
    '';
  };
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

  # /etc/machine-id is written by stage 1 from /var/lib/machine-id (generated
  # on first boot), since the root is a tmpfs.

  systemd.services."serial-getty@ttyGS0" = {
    enable = true;
    wantedBy = [ "getty.target" ];
  };

  # --- Network: USB link to the host (172.16.42.2 by DHCP); Wi-Fi in wifi.nix ---
  networking.hostName = "glass";
  networking.useDHCP = false;
  networking.useNetworkd = true;
  systemd.network.networks."10-usb0" = {
    matchConfig.Name = "usb0";
    address = [ "172.16.42.1/24" ];
    networkConfig = {
      DHCPServer = true;
      ConfigureWithoutCarrier = true;
    };
    dhcpServerConfig = {
      # The pool counts from the network address: offset 2 is 172.16.42.2
      # (offset 1 would be the Glass itself, leaving an empty pool).
      PoolOffset = 2;
      PoolSize = 1;
      EmitDNS = false;
      EmitRouter = false;
    };
  };
  networking.firewall.allowedUDPPorts = [ 67 ];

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
