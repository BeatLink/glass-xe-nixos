# Google Glass Explorer Edition (XE-C, OMAP4430, notle) on mainline Linux: the
# hardware layer, exported as nixosModules.default. Kernel, device tree,
# out-of-tree drivers, firmware and the services the hardware needs to work.
# How the system is stored, booted and used (root filesystem, stage 1, users,
# networking policy) belongs to the system importing this; the standalone
# image in nix/nixos is one such system.
#
# Cross-built from x86_64: there is no armv7l binary cache.
{
  config,
  lib,
  pkgs,
  ...
}:

let
  cfg = config.glass;
in
{
  imports = [
    ./display.nix
    ./gpu.nix
    ./wifi.nix
    ./audio.nix
    ./power.nix
    ./camera.nix
    ./battery-log.nix
  ];

  options.glass = {
    firmwareDir = lib.mkOption {
      type = lib.types.str;
      default = "/var/lib/glass-firmware";
      description = ''
        Directory on the Glass holding the BCM4330 files copied from the stock
        Android system partition: fw_bcmdhd.bin, bcmdhd.cal and bcm4330.hcd.
        Nothing in this repository puts them there; the standalone image's
        stage 1 does on first boot.
      '';
    };

    initramfs = lib.mkOption {
      type = lib.types.package;
      default = pkgs.callPackage ../initramfs { };
      defaultText = lib.literalExpression "pkgs.callPackage ./nix/initramfs { }";
      description = ''
        Stage 1 built into the kernel (CONFIG_INITRAMFS_SOURCE). The stock
        bootloader's external ramdisk would be overwritten by the decompressed
        kernel, so the kernel carries its own. Defaults to the standalone
        image's busybox stage 1.
      '';
    };

    sleep = {
      idle = lib.mkOption {
        type = lib.types.ints.unsigned;
        default = 0;
        example = 300;
        description = ''
          Suspend after this many seconds without touchpad input; 0 never.
          `glass-display sleep-after` overrides it at runtime. Apps keep the
          Glass awake with a logind sleep inhibitor (systemd-inhibit
          --what=sleep).
        '';
      };
      whenRemoved = lib.mkOption {
        type = lib.types.ints.unsigned;
        default = 0;
        example = 10;
        description = "Suspend this many seconds after the Glass is taken off; 0 never.";
      };
    };
  };

  config = {
    nixpkgs.buildPlatform = lib.mkDefault "x86_64-linux";
    nixpkgs.hostPlatform = lib.mkDefault lib.systems.examples.armv7l-hf-multiplatform;

    boot.kernelPackages = pkgs.linuxPackagesFor (
      pkgs.callPackage ../kernel { inherit (cfg) initramfs; }
    );

    boot.kernelParams = [
      "console=ttyS2,115200n8"
      "clk_ignore_unused"
      "regulator_ignore_unused"
      "pd_ignore_unused"
      # Like stock: only the lower GiB (see the memory node in the DTS).
      "mem=1024M"
      # Suspend is s2idle: OMAP4's deep sleep (device OFF) is not implemented
      # for this HS part in mainline.
      "mem_sleep_default=s2idle"
      # Writing PHY_PD to CONTROL_DEV_CONF this early freezes the Glass so hard
      # that not even the watchdog resets it (found by boot-trace bisection).
      # The USB PHY driver powers the PHY up and down itself later.
      "initcall_blacklist=__omap4430_phy_power_down"
      # Without serial, a hang must end in a warm reset (RAM, and so the ramoops
      # log, survives; a long power-button press does not). The watchdog starts
      # at boot; stage 1 or systemd keeps it fed.
      "omap_wdt.early_enable=1"
      "omap_wdt.timer_margin=60"
    ];
    systemd.settings.Manager = {
      RuntimeWatchdogSec = "30s";
      RebootWatchdogSec = "60s";
    };

    # TWL6030 power button, glasshub head detection, LTR-506 light/proximity
    # sensor (nix/extra-drivers).
    boot.extraModulePackages = [
      (config.boot.kernelPackages.callPackage ../extra-drivers { })
    ];
  };
}
