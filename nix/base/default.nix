# How a NixOS system runs on the Glass, exported as nixosModules.base. Import
# it beside the hardware layer (nixosModules.default) in any NixOS system for
# the Glass; the standalone image (nix/nixos) is one such system.
#
# Boot chain: stock bootloader -> boot.img (mainline zImage+DTB, the busybox
# stage 1 from nix/initramfs) -> one of two loaders (glass.boot.loader):
#
#   "stage1"  switch_root into the system that /data/nixos/system points at.
#             NixOS's own initrd is not used; stage 1 assembles the root
#             described by glass.boot.dataRoot before handing over.
#   "kexec"   kexec the system's own kernel, DTB and NixOS initrd, copied as a
#             loader entry to glass.boot.kexec.directory. The initrd mounts
#             whatever fileSystems says, so the root can be anything the
#             initrd can open (an encrypted btrfs, for one). The kernel
#             changes with the system; boot.img only needs the loader.
#
# Nothing else is set here: users, ssh, networking, locale and the like are the
# importing system's choice.
{
  config,
  lib,
  pkgs,
  ...
}:

let
  cfg = config.glass.boot;
  kexec = cfg.loader == "kexec";

  # Copies the system's kernel, DTB, initrd (with its secrets) and command line
  # into entries/<system>, points loader/default at it and loader/previous at
  # the entry it replaces, and removes every other entry. Each step leaves a
  # bootable state behind: entries appear by rename, links switch by rename.
  installKexecEntry = pkgs.writeShellScript "glass-install-kexec-entry" ''
    set -eu
    PATH=${lib.makeBinPath [ pkgs.coreutils ]}
    system=$1
    dir=${lib.escapeShellArg cfg.kexec.directory}
    name=$(basename "$system")
    mkdir -p "$dir/entries" "$dir/loader"

    if ! [ -e "$dir/entries/$name/cmdline" ]; then
      tmp="$dir/entries/.new-$name"
      rm -rf "$tmp"
      mkdir "$tmp"
      install -m 0644 "$system/kernel" "$tmp/zImage"
      install -m 0644 "$system/dtbs/omap4-glass-notle.dtb" "$tmp/dtb"
      install -m 0600 "$system/initrd" "$tmp/initrd"
      if [ -x "$system/append-initrd-secrets" ]; then
        "$system/append-initrd-secrets" "$tmp/initrd"
      fi
      echo "init=$system/init $(cat "$system/kernel-params")" > "$tmp/cmdline"
      sync
      mv -T "$tmp" "$dir/entries/$name"
    fi

    new="../entries/$name"
    old=$(readlink "$dir/loader/default" || true)
    if [ -n "$old" ] && [ "$old" != "$new" ]; then
      ln -sfn "$old" "$dir/loader/.previous"
      mv -T "$dir/loader/.previous" "$dir/loader/previous"
    fi
    if ! [ -s "$dir/loader/random-seed" ]; then
      head -c 512 /dev/urandom > "$dir/loader/.random-seed"
      mv "$dir/loader/.random-seed" "$dir/loader/random-seed"
    fi
    ln -sfn "$new" "$dir/loader/.default"
    mv -T "$dir/loader/.default" "$dir/loader/default"
    sync

    keep=" $new $(readlink "$dir/loader/previous" || true) "
    for entry in "$dir"/entries/*; do
      case "$keep" in *" ../entries/$(basename "$entry") "*) ;; *) rm -rf "$entry" ;; esac
    done
    sync
  '';
in
{
  imports = [ ./initrd-wifi.nix ];

  options.glass.boot = {
    loader = lib.mkOption {
      type = lib.types.enum [
        "stage1"
        "kexec"
      ];
      default = "stage1";
      description = ''
        How boot.img's stage 1 starts this system: "stage1" switches root into
        it directly (no NixOS initrd, the root from glass.boot.dataRoot);
        "kexec" boots the system's own kernel and NixOS initrd.
      '';
    };

    kexec.directory = lib.mkOption {
      type = lib.types.str;
      default = "/boot";
      example = "/data/nixos/boot";
      description = ''
        Where loader entries go. Stage 1 looks on the partition named
        nixos-boot (mount it here) or, without one, in /data/nixos/boot.
      '';
    };

    dataRoot.enable = lib.mkOption {
      type = lib.types.bool;
      default = !kexec;
      defaultText = lib.literalExpression ''config.glass.boot.loader == "stage1"'';
      description = ''
        The root on Android's userdata partition: a tmpfs / with /nix, /var,
        /home and /root bind-mounted from /data/nixos. Required by the
        "stage1" loader; with "kexec" the NixOS initrd mounts it.
      '';
    };
  };

  config = lib.mkMerge [
    {
      boot.loader.grub.enable = false;
      boot.loader.generic-extlinux-compatible.enable = false;
      boot.loader.initScript.enable = false;

      # The HS OMAP4430's RNG belongs to the secure world, so the kernel's CRNG
      # takes ~100 s of jitter entropy to initialise. Credit the seed saved on
      # /var so later boots do not wait for it. "force": with a tmpfs root
      # /etc/machine-id may be new on every boot, so systemd sees each boot as
      # a first boot and "1" never credits (random-seed-tool.c).
      systemd.services.systemd-random-seed.environment.SYSTEMD_RANDOM_SEED_CREDIT = "force";
    }

    (lib.mkIf (!kexec) {
      assertions = [
        {
          assertion = cfg.dataRoot.enable;
          message = ''glass.boot.loader = "stage1" boots only the root of glass.boot.dataRoot.'';
        }
      ];

      boot.initrd.enable = false;

      # switch-to-configuration boot/switch (scripts/deploy.sh, or a deploy tool
      # that sets the system profile) points stage 1 at the new system. The kernel
      # itself only changes when boot.img is flashed.
      boot.loader.external = {
        enable = true;
        installHook = pkgs.writeShellScript "glass-install-system" ''
          ${pkgs.coreutils}/bin/ln -sfn "$1" /data/nixos/system
        '';
      };
    })

    (lib.mkIf kexec {
      boot.loader.external = {
        enable = true;
        installHook = installKexecEntry;
      };
      # The install hook appends them to each entry's copy of the initrd.
      boot.loader.supportsInitrdSecrets = true;
      # The HS OMAP4430's RNG belongs to the secure world, so without a seed
      # the kernel's CRNG takes ~50 s to initialise, and anything in the initrd
      # that needs randomness (wpa_supplicant, clevis) waits for it. Credit
      # loader/random-seed, found through glass.loader=<partition>:<dir>
      # from stage 1; the system replaces it on every boot.
      boot.initrd.systemd = {
        storePaths = [
          "${config.boot.initrd.systemd.package}/lib/systemd/systemd-random-seed"
          "${pkgs.coreutils}/bin/sleep"
          "${pkgs.coreutils}/bin/mkdir"
          "${pkgs.coreutils}/bin/cp"
        ];
        services.glass-random-seed = {
          description = "Credit the kexec loader's random seed";
          wantedBy = [ "sysinit.target" ];
          before = [
            "sysinit.target"
            "cryptsetup-pre.target"
            "network-pre.target"
          ];
          unitConfig.DefaultDependencies = false;
          serviceConfig = {
            Type = "oneshot";
            RemainAfterExit = true;
          };
          # The initrd has no sed or seq: bash builtins and explicit paths.
          script = ''
            arg=""
            read -r -a words < /proc/cmdline
            for w in "''${words[@]}"; do
              case "$w" in glass.loader=*) arg=''${w#glass.loader=} ;; esac
            done
            [ -n "$arg" ] || exit 0
            dev=''${arg%%:*}
            dir=''${arg#*:}
            for ((i = 0; i < 50; i++)); do
              [ -b "$dev" ] && break
              ${pkgs.coreutils}/bin/sleep 0.2
            done
            ${pkgs.coreutils}/bin/mkdir -p /run/glass-loader /var/lib/systemd
            mount -t ext4 -o ro "$dev" /run/glass-loader || exit 0
            if [ -s "/run/glass-loader$dir/loader/random-seed" ]; then
              ${pkgs.coreutils}/bin/cp "/run/glass-loader$dir/loader/random-seed" /var/lib/systemd/random-seed
              SYSTEMD_RANDOM_SEED_CREDIT=force ${config.boot.initrd.systemd.package}/lib/systemd/systemd-random-seed load
            fi
            umount /run/glass-loader
          '';
        };
      };

      # A seed is only credited once: replace it as soon as the system's own
      # RNG is seeded.
      systemd.services.glass-loader-random-seed = {
        description = "Replace the kexec loader's random seed";
        wantedBy = [ "multi-user.target" ];
        after = [ "systemd-random-seed.service" ];
        unitConfig.RequiresMountsFor = cfg.kexec.directory;
        serviceConfig.Type = "oneshot";
        script = ''
          dir=${lib.escapeShellArg cfg.kexec.directory}/loader
          [ -d "$dir" ] || exit 0
          ${pkgs.coreutils}/bin/head -c 512 /dev/urandom > "$dir/.random-seed"
          ${pkgs.coreutils}/bin/sync "$dir/.random-seed"
          ${pkgs.coreutils}/bin/mv "$dir/.random-seed" "$dir/random-seed"
        '';
      };

      # The defaults name PC storage and input drivers this kernel lacks.
      boot.initrd.includeDefaultModules = false;
      # systemd's initrd asks for efivarfs, which needs an EFI this machine
      # does not have.
      boot.initrd.allowMissingModules = true;
    })

    (lib.mkIf cfg.dataRoot.enable {
      fileSystems =
        let
          bind = dir: {
            device = "/data/nixos/${dir}";
            fsType = "none";
            options = [ "bind" ];
            depends = [ "/data" ];
          };
        in
        {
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
            neededForBoot = true;
          };
          "/nix" = bind "nix";
          "/var" = bind "var";
          "/home" = bind "home";
          "/root" = bind "root";
        };
      # Stage 1 writes /etc/machine-id from /var/lib/machine-id (generated on
      # first boot), since the root is a tmpfs.
    })
  ];
}
