# How a NixOS system runs on the Glass, exported as nixosModules.base. Import
# it beside the hardware layer (nixosModules.default) in any NixOS system for
# the Glass; the standalone image (nix/nixos) is one such system.
#
# Boot chain: stock bootloader -> boot.img (mainline zImage+DTB, the busybox
# stage 1 from nix/initramfs) -> switch_root into the system that
# /data/nixos/system points at. NixOS's own initrd is not used; stage 1
# assembles the root described in fileSystems below before handing over.
#
# Nothing else is set here: users, ssh, networking, locale and the like are the
# importing system's choice.
{ pkgs, ... }:

{
  boot.initrd.enable = false;
  boot.loader.grub.enable = false;
  boot.loader.generic-extlinux-compatible.enable = false;
  # Kernel and DTB live in boot.img, not in /boot.
  boot.loader.initScript.enable = false;

  # switch-to-configuration boot/switch (scripts/deploy.sh, or a deploy tool
  # that sets the system profile) points stage 1 at the new system. The kernel
  # itself only changes when boot.img is flashed.
  boot.loader.external = {
    enable = true;
    installHook = pkgs.writeShellScript "glass-install-system" ''
      ${pkgs.coreutils}/bin/ln -sfn "$1" /data/nixos/system
    '';
  };

  # Mounted by stage 1; listed so systemd knows about them.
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

  # /etc/machine-id is written by stage 1 from /var/lib/machine-id (generated
  # on first boot), since the root is a tmpfs.

  # The HS OMAP4430's RNG belongs to the secure world, so the kernel's CRNG
  # takes ~100 s of jitter entropy to initialise. Credit the seed saved on
  # /var (persistent on /data) so later boots do not wait for it. "force":
  # with a tmpfs root /etc/machine-id is new on every boot, so systemd sees
  # each boot as a first boot and "1" never credits (random-seed-tool.c).
  systemd.services.systemd-random-seed.environment.SYSTEMD_RANDOM_SEED_CREDIT = "force";
}
